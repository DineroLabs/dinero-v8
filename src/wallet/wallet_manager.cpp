#include "wallet/orchard_account_catalog.h"
#include "wallet/selected_history.h"
#include "wallet/restore_recovery.h"
#include "wallet/unsigned_tx_builder.h"
#include <climits>
#include <cstring>
#include "wallet/wallet_manager.h"
#include "wallet/wallet_store_files.h"
#include "wallet/wallet_paths.h"
#include "consensus/coin_type.h"
#include "consensus/subsidy.h"   // For ConsensusSubsidy::UNA_PER_DIN
#include "wallet/hd_wallet.h"    // For HDWallet Taproot address methods
#include "wallet/taproot_keys.h" // Canonical TapTweak (ComputeTweakedPubkey)
#include "wallet/retired_coin_type_guard.h"
#include "wallet/shielded_derivation.h"
#include "wallet/shielded_wallet_ops.h"
#include "wallet/utxo_index.h"   // For UTXOIndex address registration
#include "wallet/hd_paths.h"
#include "common/address_script_builder.h" // For BuildScriptPubKeyFromAddress
#include "consensus/chainparams.h"       // For GetActiveChain
#include "consensus/dinero_shielded_release.h"
#include "consensus/limits.h"
#include "consensus/orchard_profile.h"
#include "wallet/descriptor_store.h"  // Phase 3C: For descriptor-based address generation
// #include "lightning/lightning_service.h"  // DISABLED: Lightning is standalone
#include "sqlite_open.h"
#include "sqlite_txn.h"
#include "common/logger.h"
#include "common/ilogger.h"           // Dependency injection interface
#include "common/production_logger.h" // Default logger implementation
#include "db/db_log.h"
#include "crypto/secure_random.h"
#include "crypto/hd_keychain.h"  // For HD wallet key derivation
#include "wallet/bip32_deriver.h"  // For BIP32 derivation (canonical engine)
#include "wallet/bip39.h"
#include "wallet/v7_p2mr_store.h"
#include "wallet/pq_derivation.h"
#include "wallet/p2mr_address.h"
#include "wallet/secure_keypair.h"
#include "consensus/pq/scheme_registry.h"
#include "crypto/sha256.h"
#include "crypto/pbkdf2.h"       // For key derivation from passphrase
#include "crypto/wallet_crypto.h"// For AES-256-GCM encryption/decryption
#include <openssl/evp.h>         // For AES-256-GCM encryption
#include <openssl/rand.h>        // For secure random bytes
#include <openssl/crypto.h>      // For OPENSSL_cleanse
#include <openssl/sha.h>         // For SHA256
#include <openssl/ripemd.h>      // For RIPEMD160
#include <secp256k1.h>           // For EC key operations
#include <secp256k1_extrakeys.h> // For x-only/taproot operations
#include <array>
#include <atomic>
#include <limits>
#include <cassert>               // For assert() in debug builds
#include "wallet/address.h"
#include "wallet/key_identity.h"  // Week 1 Day 2: KeyID for descriptor wallet
#include "wallet/key_origin.h"    // Week 1 Day 2: KeyOriginInfo for descriptor wallet
#include "address/addr_codec.h"
#include "dinero/core/common/AddressCodec.h"  // For P2TR address encoding
#include "external/bech32/bech32.hpp"  // For Bech32/Bech32m encoding
#include "primitives/block.h"    // Phase 3D: For Block structure in wallet notifications
#include "util/hex.h"             // For hex encoding/decoding binary data in settings
#include <cerrno>
#ifndef _WIN32
#include <sys/stat.h> // For stat() and file permissions
#include <unistd.h>
#else
#include <io.h>
#include <direct.h>
#endif

#include "consensus/coinbase_maturity.h"
#include <sqlite3.h>
#include <stdexcept>
#include <sstream>
#include <fstream>
#include <algorithm>
#include <charconv>
#include <cctype>
#include <chrono>
#include <set>                    // For rescanBlockchain watch_scripts matching
#include "wallet/node_interfaces.h"  // Rescan reads the chain through IWalletChainView
#include "crypto/dinero_crypto_minimal.h"

namespace dinero {

// ═══════════════════════════════════════════════════════════════
// Logging Macros - Dependency Injection Pattern
// ═══════════════════════════════════════════════════════════════
#define WLOG_DEBUG(msg) do { if (logger_) logger_->debug(msg); } while(0)
#define WLOG_INFO(msg)  do { if (logger_) logger_->info(msg); } while(0)
#define WLOG_WARN(msg)  do { if (logger_) logger_->warning(msg); } while(0)
#define WLOG_ERR(msg)   do { if (logger_) logger_->error(msg); } while(0)

// Helper function for consistent spendability logic
inline bool IsSpendable(bool is_coinbase, int confs, int minconf = 1) {
    return (!is_coinbase && confs >= minconf) || (is_coinbase && confs >= 100);
}

// ═══════════════════════════════════════════════════════════════
// Database Corruption Detection (Seatbelt)
// Log once per category, skip bad rows, continue operation
// Companion to --repair-db (the tow truck)
// ═══════════════════════════════════════════════════════════════
namespace {
    static std::atomic<int> g_corrupt_rows_skipped{0};
    static std::atomic<bool> g_repair_suggested{false};

    void logCorruptRow(const char* table, const char* column, const char* issue) {
        int count = ++g_corrupt_rows_skipped;

        // Log first few, then summarize
        if (count <= 3) {
            g_logger.warning("[DB-SEATBELT] Skipping corrupt row in " +
                           std::string(table) + "." + std::string(column) +
                           ": " + std::string(issue));
        }

        // Suggest --repair-db once after multiple issues
        if (count == 5 && !g_repair_suggested.exchange(true)) {
            g_logger.warning("[DB-SEATBELT] Multiple corrupt rows detected. "
                           "Run 'dinerod --repair-db' to scan and fix database issues.");
        }
    }
}

#ifndef _WIN32
namespace {

class ScopedUmask {
public:
    explicit ScopedUmask(mode_t new_mask) : old_mask_(::umask(new_mask)) {}
    ~ScopedUmask() { ::umask(old_mask_); }

private:
    mode_t old_mask_;
};

std::string ModeToOctal(mode_t mode) {
    std::ostringstream oss;
    oss << "0" << std::oct << (mode & 0777);
    return oss.str();
}

bool EnsurePathPermissions(const std::filesystem::path& path,
                           mode_t expected_mode,
                           bool* adjusted,
                           std::string* error_msg) {
    if (adjusted) {
        *adjusted = false;
    }

    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        if (error_msg) {
            *error_msg = "stat(" + path.string() + ") failed: " + std::string(std::strerror(errno));
        }
        return false;
    }

    mode_t current_mode = st.st_mode & 0777;
    if (current_mode == expected_mode) {
        return true;
    }

    if (::chmod(path.c_str(), expected_mode) != 0) {
        if (error_msg) {
            *error_msg = "chmod(" + path.string() + ", " + ModeToOctal(expected_mode) +
                         ") failed: " + std::string(std::strerror(errno));
        }
        return false;
    }

    if (::stat(path.c_str(), &st) != 0) {
        if (error_msg) {
            *error_msg = "post-chmod stat(" + path.string() + ") failed: " + std::string(std::strerror(errno));
        }
        return false;
    }

    mode_t verified_mode = st.st_mode & 0777;
    if (verified_mode != expected_mode) {
        if (error_msg) {
            *error_msg = "permission verification failed for " + path.string() +
                         ": expected " + ModeToOctal(expected_mode) +
                         ", got " + ModeToOctal(verified_mode);
        }
        return false;
    }

    if (adjusted) {
        *adjusted = true;
    }
    return true;
}

}  // namespace
#endif // !_WIN32

static void secureClearBytes(std::vector<uint8_t>& data) {
    if (!data.empty()) {
        OPENSSL_cleanse(data.data(), data.size());
        data.clear();
    }
}

static void secureClearString(std::string& data) {
    if (!data.empty()) {
        OPENSSL_cleanse(data.data(), data.size());
        data.clear();
    }
}

struct ScopedShieldedAccountKeys {
    wallet::shielded::ShieldedAccountKeys* keys = nullptr;

    explicit ScopedShieldedAccountKeys(
        wallet::shielded::ShieldedAccountKeys& input) : keys(&input) {}
    ScopedShieldedAccountKeys(const ScopedShieldedAccountKeys&) = delete;
    ScopedShieldedAccountKeys& operator=(const ScopedShieldedAccountKeys&) = delete;
    ~ScopedShieldedAccountKeys() {
        if (keys != nullptr) OPENSSL_cleanse(keys, sizeof(*keys));
    }
};

// Encryption flow must never reset derivation/UTXO tables.
static constexpr bool kResetAddressStateDuringEncryption = false;
static_assert(!kResetAddressStateDuringEncryption,
              "Wallet encryption must not reset address/derivation state");

namespace {

constexpr char kBip39RecoverySetting[] = "bip39_recovery_v1";
constexpr char kBip39BackupAcknowledgedSetting[] = "bip39_backup_acknowledged";
constexpr uint8_t kBip39RecoveryRecordVersion = 1;
constexpr uint8_t kBip39PassphraseRequired = 1u << 0;
constexpr size_t kBip39RecoveryNonceSize = 12;
constexpr char kBip39RecoveryKeyDomain[] = "Dinero WalletManager BIP39 recovery v1";

std::array<uint8_t, 32> DeriveBip39RecoveryKey(const std::vector<uint8_t>& seed) {
    std::vector<uint8_t> material;
    material.reserve(sizeof(kBip39RecoveryKeyDomain) - 1 + seed.size());
    material.insert(material.end(),
                    kBip39RecoveryKeyDomain,
                    kBip39RecoveryKeyDomain + sizeof(kBip39RecoveryKeyDomain) - 1);
    material.insert(material.end(), seed.begin(), seed.end());

    std::array<uint8_t, 32> key{};
    ::sha256(material.data(), material.size(), key.data());
    OPENSSL_cleanse(material.data(), material.size());
    return key;
}

constexpr char kInitialOwnerSetting[] = "wallet_initial_owner_v1";
// A restored wallet's PQ master, issued once after the restore when nothing
// was ever sealed under another master. Kept apart from the initial-owner
// envelope so that envelope keeps saying "recovered" (Orchard provenance) and
// older releases, which ignore unknown settings, still open the wallet.
constexpr const char* kRecoveredPqSetting = WalletManager::kRecoveredPqMasterSetting;
constexpr char kFreshBirthSetting[] = "wallet_fresh_birth_v1";
std::string FreshBirthKey(const std::vector<uint8_t>& seed) {
    if (seed.size() != 64) throw std::runtime_error("Fresh birth seed unavailable");
    const std::string domain = "Dinero WalletManager fresh birth v1";
    std::vector<uint8_t> material(domain.begin(), domain.end());
    material.insert(material.end(), seed.begin(), seed.end());
    std::array<uint8_t, 32> key{};
    ::sha256(material.data(), material.size(), key.data());
    secureClearBytes(material);
    std::string result(reinterpret_cast<const char*>(key.data()), key.size());
    OPENSSL_cleanse(key.data(), key.size());
    return result;
}
std::string InitialOwnerKey(const std::vector<uint8_t>& seed) {
    if (seed.size() != 64) throw std::runtime_error("Initialization seed unavailable");
    const std::string domain = "Dinero WalletManager initial PQ owner v1";
    std::vector<uint8_t> material(domain.begin(), domain.end());
    material.insert(material.end(), seed.begin(), seed.end());
    std::array<uint8_t, 32> key{};
    ::sha256(material.data(), material.size(), key.data());
    secureClearBytes(material);
    std::string result(reinterpret_cast<const char*>(key.data()), key.size());
    OPENSSL_cleanse(key.data(), key.size());
    return result;
}

std::string RecoveredPqKey(const std::vector<uint8_t>& seed) {
    if (seed.size() != 64) throw std::runtime_error("Recovery seed unavailable");
    const std::string domain = "Dinero WalletManager recovered PQ owner v1";
    std::vector<uint8_t> material(domain.begin(), domain.end());
    material.insert(material.end(), seed.begin(), seed.end());
    std::array<uint8_t, 32> key{};
    ::sha256(material.data(), material.size(), key.data());
    secureClearBytes(material);
    std::string result(reinterpret_cast<const char*>(key.data()), key.size());
    OPENSSL_cleanse(key.data(), key.size());
    return result;
}

bool ConstantTimeEqual(const std::vector<uint8_t>& lhs,
                       const std::vector<uint8_t>& rhs) {
    return lhs.size() == rhs.size() &&
           CRYPTO_memcmp(lhs.data(), rhs.data(), lhs.size()) == 0;
}

void SetRecoveryError(std::string* error_out, const std::string& message) {
    if (error_out) {
        *error_out = message;
    }
}

}  // namespace

// Helper function to convert bytes to hex string
static std::string bytesToHex(const uint8_t* bytes, size_t size) {
    static const char* hex_chars = "0123456789abcdef";
    std::string hex;
    hex.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        hex += hex_chars[(bytes[i] >> 4) & 0xF];
        hex += hex_chars[bytes[i] & 0xF];
    }
    return hex;
}

// Compute BIP341 output key for key-path spend (no script tree)
// Thin adapter — delegates to canonical TaprootKeys::ComputeTweakedPubkey
static bool ComputeTaprootOutputKey(const std::vector<uint8_t>& internal_xonly,
                                    std::array<uint8_t, 32>& output_key,
                                    ILogger* logger) {
    if (internal_xonly.size() != 32) {
        if (logger) logger->error("Taproot internal key must be 32 bytes");
        return false;
    }
    std::array<uint8_t, 32> internal_arr;
    std::copy(internal_xonly.begin(), internal_xonly.end(), internal_arr.begin());
    return dinero::TaprootKeys::ComputeTweakedPubkey(internal_arr, output_key);
}

WalletManager::WalletManager(const std::filesystem::path& dataDir,
                             ILogger* logger,
                             const std::string& walletSchemaPath)
    : dataDir_(dataDir),
      current_wallet_id_(-1),
      logger_(logger ? logger : &ProductionLogger::instance()),
      wallet_schema_path_override_(walletSchemaPath) {
    {
        // Create wallet directories with restrictive defaults.
#ifndef _WIN32
        ScopedUmask restrictive_umask(0077);
#endif
        std::filesystem::create_directories(dataDir_);
        std::filesystem::create_directories(dataDir_ / "wallets");
    }

#ifndef _WIN32
    bool adjusted = false;
    std::string perm_error;
    if (!EnsurePathPermissions(dataDir_, 0700, &adjusted, &perm_error)) {
        throw std::runtime_error("Failed to secure wallet data directory: " + perm_error);
    }
    if (adjusted) {
        WLOG_WARN("Auto-corrected wallet data directory permissions to 0700: " + dataDir_.string());
    }

    adjusted = false;
    if (!EnsurePathPermissions(dataDir_ / "wallets", 0700, &adjusted, &perm_error)) {
        throw std::runtime_error("Failed to secure wallet database directory: " + perm_error);
    }
    if (adjusted) {
        WLOG_WARN("Auto-corrected wallet database directory permissions to 0700: " +
                  (dataDir_ / "wallets").string());
    }
#endif

    // Initialize wallet registry (lightweight, always open)
    initializeRegistry();

    // Note: Individual wallet databases are opened via open(wallet_name)
    // db_ remains nullptr until a wallet is selected
}

WalletManager::~WalletManager() {
    close();
    closeRegistry();
}

void WalletManager::setUTXOIndex(dinero::UTXOIndex* utxo_index) {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (utxo_index && full_archive_v3_legacy_rescans_disabled_)
        throw std::runtime_error("Full-archive v3 wallet source cannot bind legacy wallet writers");
    if (utxo_index && utxo_index->IsFullArchiveV3MetadataOnly()) {
        throw std::runtime_error(
            "Full-archive v3 wallet index cannot be bound to legacy wallet writers");
    }
    utxo_index_ = utxo_index;
}

void WalletManager::DisableLegacyRescansForFullArchiveV3() {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (utxo_index_)
        throw std::runtime_error("Full-archive v3 wallet source still has a legacy UTXO index");
    full_archive_v3_legacy_rescans_disabled_ = true;
}

void WalletManager::MarkFullArchiveV2LegacySource() {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (full_archive_v3_legacy_rescans_disabled_)
        throw std::runtime_error("Full-archive v3 wallet source cannot be a v2 legacy source");
    full_archive_v2_legacy_source_ = true;
}

void WalletManager::MarkSnapshotV2Source() {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (full_archive_v3_legacy_rescans_disabled_)
        throw std::runtime_error("Full-archive v3 wallet source cannot be a v2 snapshot source");
    snapshot_v2_source_ = true;
}

bool WalletManager::NoteLegacyRecoveryRequiresFullArchive(uint64_t session) {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (legacy_full_archive_refused_session_ == session) return false;
    legacy_full_archive_refused_session_ = session;
    return true;
}

bool WalletManager::LegacyRecoveryRequiresFullArchive(uint64_t session) const {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    return legacy_full_archive_refused_session_ == session;
}

void WalletManager::NotePublicCoinsNeedFullHistory(uint64_t session) {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    public_coins_need_history_session_ = session;
}

bool WalletManager::PublicCoinsNeedFullHistory(uint64_t session) const {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    return session && public_coins_need_history_session_ == session;
}

std::string WalletManager::LegacyReconcileRefusal::Message() const {
    const std::string entries = std::to_string(count) + (count == 1 ? " entry" : " entries");
    std::string text = kind == Kind::HistoryNotOnChain
        ? std::string(kWalletHistoryNotOnChainPrefix) + " (" + entries + ", first at block " +
              std::to_string(first_height) + ")."
        : std::string(kWalletUnconfirmedSendsPrefix) + " (" + entries + ").";
    return text + " The wallet's keys are unchanged.";
}

bool WalletManager::NoteLegacyReconcileRefusal(uint64_t session, const LegacyReconcileRefusal& refusal) {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    const bool changed = !legacy_reconcile_refusal_ || legacy_reconcile_refusal_->first != session ||
        legacy_reconcile_refusal_->second.kind != refusal.kind ||
        legacy_reconcile_refusal_->second.count != refusal.count ||
        legacy_reconcile_refusal_->second.first_height != refusal.first_height;
    legacy_reconcile_refusal_.emplace(session, refusal);
    return changed;
}

std::optional<WalletManager::LegacyReconcileRefusal>
WalletManager::LegacyReconcileRefusalFor(uint64_t session) const {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (!legacy_reconcile_refusal_ || legacy_reconcile_refusal_->first != session) return std::nullopt;
    return legacy_reconcile_refusal_->second;
}

void WalletManager::ClearLegacyReconcileRefusal(uint64_t session) {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (legacy_reconcile_refusal_ && legacy_reconcile_refusal_->first == session)
        legacy_reconcile_refusal_.reset();
    if (legacy_reconcile_wait_ && legacy_reconcile_wait_->first == session)
        legacy_reconcile_wait_.reset();
}

void WalletManager::NoteLegacyReconcileWait(uint64_t session, std::string reason) {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    legacy_reconcile_wait_.emplace(session, std::move(reason));
}

std::optional<std::string> WalletManager::LegacyReconcileWaitFor(uint64_t session) const {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    if (!legacy_reconcile_wait_ || legacy_reconcile_wait_->first != session) return std::nullopt;
    return legacy_reconcile_wait_->second;
}

bool WalletManager::LegacyRescansDisabledForFullArchiveV3() const {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    return full_archive_v3_legacy_rescans_disabled_;
}

std::string WalletManager::resolveWalletSchemaPath() const {
    auto isEmbeddedContainerPath = [](const std::filesystem::path& path) {
        const std::string s = path.string();
        return s.find("/Library/Containers/") != std::string::npos ||
               s.find("/var/mobile/Containers/") != std::string::npos;
    };

    std::vector<std::filesystem::path> candidates;
    candidates.reserve(8);

    if (!wallet_schema_path_override_.empty()) {
        candidates.emplace_back(wallet_schema_path_override_);
    }

    candidates.emplace_back(dataDir_ / "schema" / "wallet_schema.sql");
    candidates.emplace_back(dataDir_ / "wallet_schema.sql");

    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec) {
        candidates.emplace_back(cwd / "resources" / "schema" / "wallet_schema.sql");
        candidates.emplace_back(cwd / "wallet_schema.sql");
    }

    // Source-tree fallback for developer builds.
    // Never use this in embedded app-container runtime.
    if (!isEmbeddedContainerPath(dataDir_)) {
        candidates.emplace_back(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                                "resources" / "schema" / "wallet_schema.sql");
    }

    for (const auto& candidate : candidates) {
        std::error_code stat_ec;
        if (candidate.empty()) {
            continue;
        }
        if (!std::filesystem::exists(candidate, stat_ec) || stat_ec) {
            continue;
        }
        if (!std::filesystem::is_regular_file(candidate, stat_ec) || stat_ec) {
            continue;
        }

        std::ifstream probe(candidate.string());
        if (probe.is_open()) {
            return candidate.string();
        }
    }

    return "";
}

void WalletManager::initializeRegistry() {
    const auto registryPath = dinero::wallet::Utf8String(dataDir_ / "wallet_registry.db");

    WLOG_INFO("WalletManager opening registry: " + registryPath);

    // Use unified SQLite opener
    auto opened = open_sqlite(registryPath);
    if (opened.rc != SQLITE_OK) {
        throw std::runtime_error("Cannot open wallet registry: " + opened.errmsg);
    }
    registry_db_ = opened.db;

    WLOG_INFO("Wallet registry opened successfully");

    // Enable WAL mode and foreign keys
    exec(registry_db_, "PRAGMA foreign_keys = ON");
    exec(registry_db_, "PRAGMA journal_mode = WAL");
    exec(registry_db_, "PRAGMA trusted_schema = OFF");

    // Create registry tables if they don't exist
    // Schema: wallets (id, name, path, network, encrypted, fingerprint, created_at, last_opened)
    exec(registry_db_, R"(
        CREATE TABLE IF NOT EXISTS wallets (
            id INTEGER PRIMARY KEY,
            name TEXT NOT NULL UNIQUE,
            path TEXT NOT NULL UNIQUE,
            network TEXT NOT NULL DEFAULT 'mainnet',
            encrypted INTEGER NOT NULL DEFAULT 0,
            fingerprint BLOB,
            created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
            last_opened INTEGER
        )
    )");

    // Selection is an explicit wallet ID, not an ordering of wall-clock times.
    // Existing registries with no selection retain the legacy startup fallback.
    exec(registry_db_, R"(
        CREATE TABLE IF NOT EXISTS wallet_selection (
            singleton INTEGER PRIMARY KEY CHECK(singleton = 1),
            wallet_id INTEGER NOT NULL REFERENCES wallets(id) ON DELETE CASCADE
        )
    )");

    exec(registry_db_, "CREATE INDEX IF NOT EXISTS idx_registry_name ON wallets(name)");
    exec(registry_db_, "CREATE INDEX IF NOT EXISTS idx_registry_encrypted ON wallets(encrypted)");
    exec(registry_db_, "CREATE INDEX IF NOT EXISTS idx_registry_last_opened ON wallets(last_opened)");

    exec(registry_db_, R"(
        CREATE TABLE IF NOT EXISTS schema_version (
            version INTEGER PRIMARY KEY,
            applied_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
        )
    )");

    exec(registry_db_, "INSERT OR IGNORE INTO schema_version (version) VALUES (1)");

    removeRowsLeftByOldNameRule();

    WLOG_INFO("Wallet registry initialized");
}

namespace {
std::string CleanWalletName(const std::string& in, bool keepLetters);  // defined with sanitize()

}  // namespace

namespace wallet {

std::vector<std::filesystem::path> WalletStoreFiles(const std::filesystem::path& wallets_dir,
                                                    const std::string& name) {
    std::vector<std::filesystem::path> out;
    for (const std::string& stem : {"v7_p2mr_" + name + ".sqlite", "shielded_notes_" + name + ".sqlite"}) {
        for (const char* suffix : {"", "-wal", "-shm", "-journal"}) out.push_back(wallets_dir / Utf8Path(stem + suffix));
    }
    return out;
}

std::vector<std::filesystem::path> SetAsideCopiesOf(const std::filesystem::path& wallets_dir,
                                                    const std::string& name) {
    std::vector<std::filesystem::path> out;
    std::error_code folder_ec;
    if (!std::filesystem::exists(wallets_dir, folder_ec) && !folder_ec) return out;  // no folder, nothing in it
    const std::string db = "wallet_" + name + ".db";
    std::error_code ec;
    for (std::filesystem::directory_iterator it(wallets_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string file = Utf8String(it->path().filename());
        if (file.size() > db.size() && file.compare(0, db.size(), db) == 0 &&
            (file.compare(db.size(), 25, ".backup-before-set-aside-") == 0 ||
             file.compare(db.size(), 20, ".recovery-set-aside-") == 0) &&
            IsSetAsideCompanion(file))
            out.push_back(it->path());
    }
    if (ec) throw std::runtime_error("Cannot list " + Utf8String(wallets_dir) + ": " + ec.message());
    std::sort(out.begin(), out.end());
    return out;
}

namespace {
void RenameFile(const StoreRename& rename, const std::filesystem::path& from, const std::filesystem::path& to,
                std::error_code& ec) {
    if (rename) rename(from, to, ec);
    else std::filesystem::rename(from, to, ec);
}
}  // namespace

bool WalletStoresAside::PutBack(const StoreRename& rename) {
    bool all = true;
    for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
        std::error_code ec;
        RenameFile(rename, it->second, it->first, ec);
        if (ec) {
            all = false;
            g_logger.error("Could not move " + Utf8String(it->second) + " back to " + Utf8String(it->first) + ": " +
                           ec.message());
        }
    }
    if (all) {
        moved.clear();
        std::error_code ec;
        if (!folder.empty()) std::filesystem::remove(folder, ec);  // only if empty
    }
    return all;
}

WalletStoresAside MoveWalletStoresAside(const std::filesystem::path& wallets_dir, const std::string& name,
                                        const StoreRename& rename) {
    WalletStoresAside aside;
    std::vector<std::filesystem::path> present;
    for (const auto& file : WalletStoreFiles(wallets_dir, name)) {
        std::error_code ec;
        if (std::filesystem::exists(file, ec) || ec) present.push_back(file);
    }
    // The copies a node kept when it trimmed this wallet to its chain: a later
    // wallet under the name must not find a copy of this one as its own.
    for (auto& copy : SetAsideCopiesOf(wallets_dir, name)) present.push_back(std::move(copy));
    if (present.empty()) return aside;
    const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const std::filesystem::path base = wallets_dir / "leftover" / Utf8Path(name + "-" + std::to_string(stamp));
    std::filesystem::path folder = base;
    for (int n = 2; ; ++n) {
        std::error_code ec;
        std::filesystem::create_directories(folder.parent_path(), ec);
        if (ec) throw std::runtime_error("Cannot create " + Utf8String(folder.parent_path()) + ": " + ec.message());
        if (std::filesystem::create_directory(folder, ec)) break;  // a new, empty folder
        if (ec || n > 1000) throw std::runtime_error("Cannot create a folder for old files of '" + name + "'");
        folder = Utf8Path(Utf8String(base) + "-" + std::to_string(n));
    }
    aside.folder = folder;
    for (const auto& file : present) {
        std::error_code ec;
        RenameFile(rename, file, folder / file.filename(), ec);
        if (ec) {
            const std::string why = "Cannot move " + Utf8String(file.filename()) + " aside: " + ec.message();
            if (!aside.PutBack(rename))
                throw std::runtime_error(why + "; files already moved are left in " + Utf8String(folder));
            throw std::runtime_error(why);
        }
        aside.moved.emplace_back(file, folder / file.filename());
    }
    return aside;
}

}  // namespace wallet

void WalletManager::removeRowsLeftByOldNameRule() {
    // Nodes before this version stored a new wallet under its name with every
    // non-ASCII letter and punctuation mark dropped ("Štednja" -> "tednja"),
    // then wrote a second row under the name as typed, pointing at a file that
    // never existed. That row lists a wallet that cannot be opened. Remove a
    // row only when all of this holds, so no other row is ever touched:
    //   - the old rule changes its name, and the row under the old-rule name
    //     has its wallet file (old nodes stored every real wallet that way);
    //   - nothing exists under the row's own name: no file at its stored
    //     path, no wallet_<name>.db (or -wal) and no p2mr or note sidecar.
    // A selection pointing at the removed row moves to that wallet.
    struct Row { sqlite3_int64 id; std::string name; std::string path; };
    std::vector<Row> rows;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(registry_db_, "SELECT id, name, path FROM wallets", -1, &stmt, nullptr) != SQLITE_OK) {
            if (stmt) sqlite3_finalize(stmt);
            WLOG_WARN("Wallet registry: could not read rows to check for old-name leftovers");
            return;
        }
        const auto text = [&](int column) {
            const unsigned char* t = sqlite3_column_text(stmt, column);
            return t ? std::string(reinterpret_cast<const char*>(t)) : std::string();
        };
        while (sqlite3_step(stmt) == SQLITE_ROW) rows.push_back({sqlite3_column_int64(stmt, 0), text(1), text(2)});
        sqlite3_finalize(stmt);
    }

    const std::filesystem::path wallets_dir = dataDir_ / "wallets";
    // A path that cannot be checked counts as present: keep the row.
    const auto present = [](const std::filesystem::path& p) {
        std::error_code ec;
        const bool exists = std::filesystem::exists(p, ec);
        return exists || static_cast<bool>(ec);
    };
    // A stored path or name that is not valid UTF-8 (an older build may have
    // written one in the ANSI code page) cannot be checked either: present.
    const auto present_utf8 = [&](const std::filesystem::path& dir, const std::string& utf8) {
        try {
            return present(dir / dinero::wallet::Utf8Path(utf8));
        } catch (const std::exception&) {
            return true;
        }
    };
    const auto anything_under = [&](const Row& row) {
        if (!row.path.empty() && present_utf8({}, row.path)) return true;
        for (const std::string& file : {"wallet_" + row.name + ".db", "wallet_" + row.name + ".db-wal",
                                        "v7_p2mr_" + row.name + ".sqlite", "shielded_notes_" + row.name + ".sqlite"}) {
            if (present_utf8(wallets_dir, file)) return true;
        }
        return false;
    };

    for (const Row& row : rows) {
        const std::string old_name = CleanWalletName(row.name, /*keepLetters=*/false);
        if (old_name.empty() || old_name == row.name) continue;
        const auto sibling = std::find_if(rows.begin(), rows.end(), [&](const Row& r) { return r.name == old_name; });
        if (sibling == rows.end()) continue;
        const bool sibling_has_file = (!sibling->path.empty() && present_utf8({}, sibling->path)) ||
                                      present_utf8(wallets_dir, "wallet_" + old_name + ".db");
        if (!sibling_has_file || anything_under(row)) continue;

        bool ok = sqlite3_exec(registry_db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
        const auto step = [&](const char* sql, sqlite3_int64 a, sqlite3_int64 b, bool two) {
            sqlite3_stmt* stmt = nullptr;
            bool done = sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr) == SQLITE_OK;
            if (done) {
                sqlite3_bind_int64(stmt, 1, a);
                if (two) sqlite3_bind_int64(stmt, 2, b);
                done = sqlite3_step(stmt) == SQLITE_DONE;
            }
            if (stmt) sqlite3_finalize(stmt);
            return done;
        };
        ok = ok && step("UPDATE wallet_selection SET wallet_id = ?1 WHERE wallet_id = ?2", sibling->id, row.id, true);
        ok = ok && step("DELETE FROM wallets WHERE id = ?1", row.id, 0, false);
        ok = ok && sqlite3_exec(registry_db_, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
        if (!ok) {
            sqlite3_exec(registry_db_, "ROLLBACK", nullptr, nullptr, nullptr);
            WLOG_WARN("Wallet registry: could not remove the row left under the typed name of wallet '" +
                      old_name + "'");
            continue;
        }
        WLOG_WARN("Wallet registry: removed a row with no wallet file that an older version left under the "
                  "typed name of wallet '" + old_name + "'; that wallet is unchanged");
    }
}

void WalletManager::initializeDatabase() {
    // This method is now called per-wallet when open() is invoked
    // It opens the specific wallet_<name>.db file
    if (!db_) {
        throw std::runtime_error("initializeDatabase() called but db_ is nullptr - use open(wallet_name) instead");
    }

    WLOG_INFO("Initializing wallet database");

    // Enable foreign keys and WAL mode
    exec(db_, "PRAGMA foreign_keys = ON");
    exec(db_, "PRAGMA journal_mode = WAL");
    exec(db_, "PRAGMA trusted_schema = OFF");

    // Run schema migrations (upgrades database to current version)
    migrate(db_);
    ensureWalletIdentityRow();

    // Run health check
    runHealthCheck();

    // Check file permissions
    checkFilePermissions();

    WLOG_INFO("Wallet database initialized");
}

void WalletManager::ensureWalletIdentityRow() {
    if (!db_) {
        return;
    }
    if (!tableExists(db_, "wallets")) {
        return;
    }

    sqlite3_stmt* stmt = nullptr;
    const char* exists_sql = "SELECT 1 FROM wallets WHERE id = 1 LIMIT 1";
    if (sqlite3_prepare_v2(db_, exists_sql, -1, &stmt, nullptr) == SQLITE_OK) {
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc == SQLITE_ROW) {
            return;
        }
    } else {
        if (stmt) sqlite3_finalize(stmt);
        WLOG_WARN("Failed to probe wallets(id=1): " + std::string(sqlite3_errmsg(db_)));
    }

    std::string wallet_name = current_;
    if (wallet_name.empty() && tableExists(db_, "wallet_meta")) {
        const char* name_sql = "SELECT name FROM wallet_meta WHERE id = 1 LIMIT 1";
        if (sqlite3_prepare_v2(db_, name_sql, -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                const char* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (text && text[0] != '\0') {
                    wallet_name = text;
                }
            }
            sqlite3_finalize(stmt);
        } else if (stmt) {
            sqlite3_finalize(stmt);
        }
    }
    if (wallet_name.empty()) {
        wallet_name = "default";
    }

    auto ensure_inserted = [&](const std::string& candidate_name) -> bool {
        sqlite3_stmt* insert_stmt = nullptr;
        const char* insert_sql = "INSERT OR IGNORE INTO wallets (id, name) VALUES (1, ?)";
        if (sqlite3_prepare_v2(db_, insert_sql, -1, &insert_stmt, nullptr) != SQLITE_OK) {
            if (insert_stmt) sqlite3_finalize(insert_stmt);
            return false;
        }
        sqlite3_bind_text(insert_stmt, 1, candidate_name.c_str(), -1, SQLITE_TRANSIENT);
        const int step_rc = sqlite3_step(insert_stmt);
        sqlite3_finalize(insert_stmt);
        if (step_rc != SQLITE_DONE) {
            return false;
        }

        sqlite3_stmt* verify_stmt = nullptr;
        if (sqlite3_prepare_v2(db_, exists_sql, -1, &verify_stmt, nullptr) != SQLITE_OK) {
            if (verify_stmt) sqlite3_finalize(verify_stmt);
            return false;
        }
        const bool found = (sqlite3_step(verify_stmt) == SQLITE_ROW);
        sqlite3_finalize(verify_stmt);
        return found;
    };

    if (ensure_inserted(wallet_name)) {
        WLOG_WARN("Inserted missing wallets(id=1) identity row for compatibility");
        return;
    }

    if (ensure_inserted(wallet_name + "_id1")) {
        WLOG_WARN("Inserted missing wallets(id=1) identity row using fallback name");
        return;
    }

    WLOG_ERR("Failed to create wallets(id=1) identity row; address inserts may fail with FK errors");
}

void WalletManager::migrate(sqlite3* db) {
    int version = getUserVersion(db);
    
    if (version < 1) {
        // Create wallets table
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS wallets (
                id INTEGER PRIMARY KEY,
                name TEXT NOT NULL UNIQUE,
                seed_fingerprint BLOB,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");
        
        // Create addresses table with wallet_id FK
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS addresses (
                id INTEGER PRIMARY KEY,
                wallet_id INTEGER NOT NULL REFERENCES wallets(id) ON DELETE CASCADE,
                account INTEGER NOT NULL DEFAULT 0,
                change INTEGER NOT NULL DEFAULT 0,
                idx INTEGER NOT NULL,
                address TEXT NOT NULL,
                pubkey BLOB,
                label TEXT,
                type TEXT NOT NULL DEFAULT 'p2wpkh' CHECK(type IN('p2wpkh','p2wsh','p2tr')),
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                UNIQUE(wallet_id, account, change, idx),
                UNIQUE(address)
            )
        )");
        
        // Create indexes
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_wallet ON addresses(wallet_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_path ON addresses(wallet_id, account, change, idx)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_bech32 ON addresses(address)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_label ON addresses(wallet_id, label)");
        
        setUserVersion(db, 1);
    }
    
    if (version < 2) {
        // Create wallet_addresses table for external address book entries
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS wallet_addresses (
                id INTEGER PRIMARY KEY,
                wallet_id INTEGER NOT NULL REFERENCES wallets(id) ON DELETE CASCADE,
                address TEXT NOT NULL,
                label TEXT,
                account INTEGER,
                change INTEGER,
                idx INTEGER,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                UNIQUE(wallet_id, address)
            )
        )");
        
        // Create indexes
        exec(db, "CREATE INDEX IF NOT EXISTS idx_wallet_addr_wallet ON wallet_addresses(wallet_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_wallet_addr_address ON wallet_addresses(address)");
        
        setUserVersion(db, 2);
    }
    
    if (version < 3) {
        // Create watch_scripts table for chainstate sync
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS watch_scripts (
                script_pubkey BLOB PRIMARY KEY,
                path TEXT,
                is_change INTEGER NOT NULL DEFAULT 0,
                last_seen_height INTEGER NOT NULL DEFAULT 0,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");
        
        // Create sync_meta table for rescan tracking
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS sync_meta (
                id INTEGER PRIMARY KEY CHECK (id=1),
                last_scanned_height INTEGER NOT NULL DEFAULT 0,
                birth_height INTEGER NOT NULL DEFAULT 0,
                gap_limit INTEGER NOT NULL DEFAULT 20,
                updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");

        // Initialize sync_meta with birth_height=0 (updated by RPC on wallet creation)
        exec(db, "INSERT OR IGNORE INTO sync_meta (id, birth_height, gap_limit) VALUES (1, 0, 20)");

        // Create indexes for watch_scripts
        exec(db, "CREATE INDEX IF NOT EXISTS idx_watch_scripts_path ON watch_scripts(path)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_watch_scripts_change ON watch_scripts(is_change)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_watch_scripts_height ON watch_scripts(last_seen_height)");

        setUserVersion(db, 3);
    }
    
    if (version < 4) {
        // Create transactions table for wallet transaction history
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS transactions (
                id INTEGER PRIMARY KEY,
                wallet_id INTEGER NOT NULL REFERENCES wallets(id) ON DELETE CASCADE,
                txid TEXT NOT NULL,
                address TEXT NOT NULL,
                amount REAL NOT NULL,
                confirmations INTEGER NOT NULL DEFAULT 0,
                category TEXT NOT NULL,
                label TEXT,
                time INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                is_coinbase INTEGER NOT NULL DEFAULT 0,
                UNIQUE(wallet_id, txid, address)
            )
        )");
        
        // Create indexes for transaction queries
        exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_wallet_id ON transactions(wallet_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_address ON transactions(address)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_category ON transactions(category)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_time ON transactions(time DESC)");
        
        setUserVersion(db, 4);
        WLOG_INFO("Database migrated to schema version 4 with transactions table");
    }
    
    if (version < 5) {
        // Create UTXOs table for precise accounting
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS utxos (
                id INTEGER PRIMARY KEY,
                wallet_id INTEGER NOT NULL REFERENCES wallets(id) ON DELETE CASCADE,
                txid TEXT NOT NULL,
                vout INTEGER NOT NULL,
                address TEXT NOT NULL,
                amount INTEGER NOT NULL,
                script_pubkey TEXT NOT NULL,
                height INTEGER NOT NULL,
                is_coinbase INTEGER NOT NULL DEFAULT 0,
                is_mature INTEGER NOT NULL DEFAULT 0,
                is_spent INTEGER NOT NULL DEFAULT 0,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                UNIQUE(wallet_id, txid, vout)
            )
        )");
        
        // Create indexes for UTXO queries
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_wallet_id ON utxos(wallet_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_spent ON utxos(is_spent)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_mature ON utxos(is_mature)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_coinbase ON utxos(is_coinbase)");
        
        // Create tip table to track blockchain height
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS tip (
                rowid INTEGER PRIMARY KEY CHECK (rowid = 1),
                height INTEGER NOT NULL DEFAULT 0
            )
        )");
        
            // Initialize tip table if empty
            exec(db, "INSERT OR IGNORE INTO tip (rowid, height) VALUES (1, 0)");

            setUserVersion(db, 5);
            WLOG_INFO("Database migrated to schema version 5 with UTXOs and tip tables");
    }
    
    // Future migrations would go here
    if (version < 6) {
        // Add indices for wallet queries
        exec(db, R"(
            CREATE INDEX IF NOT EXISTS idx_utxos_wallet_spent_height
            ON utxos(wallet_id, is_spent, height)
        )");

        exec(db, R"(
            CREATE INDEX IF NOT EXISTS idx_utxos_wallet_spent_coinbase_height
            ON utxos(wallet_id, is_spent, is_coinbase, height)
        )");

        exec(db, R"(
            CREATE INDEX IF NOT EXISTS idx_utxos_wallet_spent_coinbase
            ON utxos(wallet_id, is_spent, is_coinbase)
        )");

        // Run ANALYZE to update query planner statistics
        exec(db, "ANALYZE");

        setUserVersion(db, 6);
        WLOG_INFO("Database migrated to schema version 6 with UTXOs, tip tables, indices, and ANALYZE");
    }

    if (version < 7) {
        // ═══════════════════════════════════════════════════════════════
        // Phase 1: HD Wallet Private Key Derivation - Database Schema
        // ═══════════════════════════════════════════════════════════════

        // Create hd_seeds table for encrypted master seed storage
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS hd_seeds (
                id INTEGER PRIMARY KEY CHECK (id = 1),
                encrypted_seed BLOB NOT NULL,
                salt BLOB NOT NULL,
                coin_type INTEGER NOT NULL DEFAULT 1448,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");

        // Create address_derivation_paths table for tracking HD derivation
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS address_derivation_paths (
                address TEXT PRIMARY KEY,
                derivation_path TEXT NOT NULL,
                script_pubkey TEXT,
                account INTEGER NOT NULL DEFAULT 0,
                change INTEGER NOT NULL DEFAULT 0,
                address_index INTEGER NOT NULL,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");

        // Create indexes for HD wallet queries
        exec(db, "CREATE INDEX IF NOT EXISTS idx_derivation_path ON address_derivation_paths(derivation_path)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_address_derivation_paths_script_pubkey ON address_derivation_paths(script_pubkey)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_derivation_account_change ON address_derivation_paths(account, change, address_index)");

        setUserVersion(db, 7);
        WLOG_INFO("Database migrated to schema version 7 with HD wallet tables (hd_seeds, address_derivation_paths)");
    }

    if (version < 8) {
        // ═══════════════════════════════════════════════════════════════
        // Phase 2: Taproot Support - Add 'p2tr' to addresses table CHECK constraint
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 8: Adding Taproot (p2tr) address support");

        // SQLite doesn't support ALTER TABLE for CHECK constraints, so we need to recreate the table
        exec(db, "PRAGMA foreign_keys=off");

        // Backup existing data
        exec(db, "CREATE TEMPORARY TABLE addresses_backup AS SELECT * FROM addresses");

        // Drop old table
        exec(db, "DROP TABLE addresses");

        // Recreate with updated CHECK constraint
        exec(db, R"(
            CREATE TABLE addresses (
                id INTEGER PRIMARY KEY,
                wallet_id INTEGER NOT NULL REFERENCES wallets(id) ON DELETE CASCADE,
                account INTEGER NOT NULL DEFAULT 0,
                change INTEGER NOT NULL DEFAULT 0,
                idx INTEGER NOT NULL,
                address TEXT NOT NULL,
                pubkey BLOB,
                label TEXT,
                type TEXT NOT NULL DEFAULT 'p2wpkh' CHECK(type IN('p2wpkh','p2wsh','p2tr')),
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                UNIQUE(wallet_id, account, change, idx),
                UNIQUE(address)
            )
        )");

        // Restore data
        exec(db, "INSERT INTO addresses SELECT * FROM addresses_backup");
        exec(db, "DROP TABLE addresses_backup");

        // Recreate indexes
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_wallet ON addresses(wallet_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_path ON addresses(wallet_id, account, change, idx)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_bech32 ON addresses(address)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_label ON addresses(wallet_id, label)");

        exec(db, "PRAGMA foreign_keys=on");

        setUserVersion(db, 8);
        WLOG_INFO("Database migrated to schema version 8 with Taproot (p2tr) address support");
    }

    if (version < 9) {
        // ═══════════════════════════════════════════════════════════════
        // Phase: Wallet Security - Encryption metadata tracking
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 9: Adding encryption metadata table");

        // Create encryption_metadata table for tracking wallet encryption state
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS encryption_metadata (
                id INTEGER PRIMARY KEY CHECK (id = 1),
                encrypted INTEGER NOT NULL DEFAULT 0,          -- 1 if encrypted, 0 if not
                kdf TEXT NOT NULL DEFAULT 'argon2id',           -- Key derivation function
                kdf_iterations INTEGER,                         -- Argon2id time cost (iterations)
                kdf_memory_kb INTEGER,                          -- Argon2id memory cost in KB
                kdf_parallelism INTEGER,                        -- Argon2id parallelism factor
                cipher TEXT NOT NULL DEFAULT 'AES-256-GCM',     -- Encryption cipher
                salt BLOB,                                      -- Argon2id salt (16 bytes for encrypted wallets)
                nonce BLOB,                                     -- AES-GCM nonce/IV (12 bytes for encrypted wallets)
                master_fingerprint BLOB,                        -- BIP32 master key fingerprint (4 bytes, hex: 8 chars)
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");

        // Create index for encryption metadata queries
        exec(db, "CREATE INDEX IF NOT EXISTS idx_encryption_encrypted ON encryption_metadata(encrypted)");

        // Update hd_seeds table to store encrypted seed with tag
        // The encrypted_seed column now stores: salt + nonce + ciphertext + tag
        // For unencrypted wallets, it stores the raw seed
        exec(db, R"(
            ALTER TABLE hd_seeds
            ADD COLUMN encryption_version INTEGER NOT NULL DEFAULT 1
        )");

        setUserVersion(db, 9);
        WLOG_INFO("Database migrated to schema version 9 with encryption metadata tracking");
    }

    if (version < 10) {
        // ═══════════════════════════════════════════════════════════════
        // Week 1 Day 2: Descriptor Wallet Foundation - KeyID tracking
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 10: Adding KeyID and wallet_id columns for descriptor wallet");

        // Add wallet_id column for per-wallet database architecture (always 1)
        if (!columnExists(db, "addresses", "wallet_id")) {
            exec(db, "ALTER TABLE addresses ADD COLUMN wallet_id INTEGER NOT NULL DEFAULT 1");
            exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_wallet ON addresses(wallet_id)");
        }

        // Add KeyID columns to addresses table
        // - key_id: primary identifier (HASH160 of pubkey)
        // - internal_key_id: for Taproot internal key (before TapTweak)
        // - output_key_id: for Taproot output key (after TapTweak)
        //
        // For P2WPKH: only key_id is populated
        // For Taproot: all three are populated (key_id == internal_key_id)

        exec(db, "ALTER TABLE addresses ADD COLUMN key_id BLOB");
        exec(db, "ALTER TABLE addresses ADD COLUMN internal_key_id BLOB");
        exec(db, "ALTER TABLE addresses ADD COLUMN output_key_id BLOB");

        // Add indexes for KeyID lookups (critical for IsMine queries)
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_key_id ON addresses(key_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_addr_output_key_id ON addresses(output_key_id)");

        setUserVersion(db, 10);
        WLOG_INFO("Database migrated to schema version 10 with wallet_id and KeyID columns");
    }

    // Version 11: Add script_pubkey column for Bitcoin-grade ownership checks
    if (version < 11) {
        WLOG_INFO("Migrating database to version 11: Adding script_pubkey column");

        if (!columnExists(db, "addresses", "script_pubkey")) {
            exec(db, "ALTER TABLE addresses ADD COLUMN script_pubkey TEXT");
            WLOG_INFO("Added script_pubkey column to addresses table");
        }

        setUserVersion(db, 11);
        WLOG_INFO("Database migrated to schema version 11 with script_pubkey column");
    }

    // Version 12: Add script_pubkey to address_derivation_paths for scriptPubKey-based key lookups
    if (version < 12) {
        WLOG_INFO("Migrating database to version 12: Adding script_pubkey to address_derivation_paths");

        if (!columnExists(db, "address_derivation_paths", "script_pubkey")) {
            exec(db, "ALTER TABLE address_derivation_paths ADD COLUMN script_pubkey TEXT");
            WLOG_INFO("Added script_pubkey column to address_derivation_paths table");

            // Backfill script_pubkey from addresses table where possible
            exec(db, R"(
                UPDATE address_derivation_paths
                SET script_pubkey = (
                    SELECT script_pubkey
                    FROM addresses
                    WHERE addresses.address = address_derivation_paths.address
                )
                WHERE EXISTS (
                    SELECT 1
                    FROM addresses
                    WHERE addresses.address = address_derivation_paths.address
                )
            )");
            WLOG_INFO("Backfilled script_pubkey values from addresses table");

            // Create index for fast scriptPubKey-based lookups
            exec(db, "CREATE INDEX IF NOT EXISTS idx_address_derivation_paths_script_pubkey ON address_derivation_paths(script_pubkey)");
            WLOG_INFO("Created index on script_pubkey column");
        }

        setUserVersion(db, 12);
        WLOG_INFO("Database migrated to schema version 12 with scriptPubKey-based key lookups");
    }

    // Version 13: Fix transactions table schema for wallet history
    // (Phase 35.1.1 - Wallet Transaction Ingestion)
    if (version < 13) {
        WLOG_INFO("Migrating database to version 13: Fixing transactions table schema");

        // Add missing columns for transaction history
        if (!columnExists(db, "transactions", "address")) {
            exec(db, "ALTER TABLE transactions ADD COLUMN address TEXT");
            WLOG_INFO("Added address column to transactions table");
        }

        if (!columnExists(db, "transactions", "amount")) {
            exec(db, "ALTER TABLE transactions ADD COLUMN amount REAL NOT NULL DEFAULT 0");
            WLOG_INFO("Added amount column to transactions table");
        }

        if (!columnExists(db, "transactions", "category")) {
            exec(db, "ALTER TABLE transactions ADD COLUMN category TEXT NOT NULL DEFAULT 'unknown'");
            WLOG_INFO("Added category column to transactions table");
        }

        if (!columnExists(db, "transactions", "label")) {
            exec(db, "ALTER TABLE transactions ADD COLUMN label TEXT");
            WLOG_INFO("Added label column to transactions table");
        }

        setUserVersion(db, 13);
        WLOG_INFO("Database migrated to schema version 13 with complete transactions schema");
    }

    // Version 14: Add height column for transaction history reorg handling
    // (Phase 36 - Transaction History Reorg Handling)
    if (version < 14) {
        WLOG_INFO("Migrating database to version 14: Adding height column to transactions table");

        // Add height column to track which block the transaction was confirmed in
        if (!columnExists(db, "transactions", "height")) {
            exec(db, "ALTER TABLE transactions ADD COLUMN height INTEGER NOT NULL DEFAULT 0");
            WLOG_INFO("Added height column to transactions table");

            // Create index for efficient reorg queries (delete by height)
            exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_height ON transactions(height)");
            WLOG_INFO("Created index on transactions.height");
        }

        setUserVersion(db, 14);
        WLOG_INFO("Database migrated to schema version 14 with reorg support");
    }

    if (version < 15) {
        // ═══════════════════════════════════════════════════════════════
        // Add imported_keys table for importprivkey support
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 15: Adding imported_keys table");

        // Create imported_keys table for manually imported private keys
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS imported_keys (
                address TEXT PRIMARY KEY,
                private_key_enc TEXT NOT NULL,
                label TEXT DEFAULT '',
                created_at TEXT NOT NULL DEFAULT (datetime('now'))
            )
        )");

        // Create index for efficient lookups
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_keys_address ON imported_keys(address)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_keys_created ON imported_keys(created_at)");

        setUserVersion(db, 15);
        WLOG_INFO("Database migrated to schema version 15 with imported_keys table");
    }

    if (version < 16) {
        // ═══════════════════════════════════════════════════════════════
        // BIP86 Taproot Default: Add wallet_policy column to wallet_meta
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 16: Adding wallet_policy column");

        // Check if wallet_meta table exists
        sqlite3_stmt* check_stmt = nullptr;
        const char* check_sql = "SELECT name FROM sqlite_master WHERE type='table' AND name='wallet_meta'";
        if (sqlite3_prepare_v2(db, check_sql, -1, &check_stmt, nullptr) == SQLITE_OK) {
            int rc = sqlite3_step(check_stmt);
            sqlite3_finalize(check_stmt);

            if (rc == SQLITE_ROW) {
                // wallet_meta table exists, check if wallet_policy column already exists
                sqlite3_stmt* col_check = nullptr;
                const char* col_sql = "SELECT COUNT(*) FROM pragma_table_info('wallet_meta') WHERE name='wallet_policy'";
                bool column_exists = false;

                if (sqlite3_prepare_v2(db, col_sql, -1, &col_check, nullptr) == SQLITE_OK) {
                    if (sqlite3_step(col_check) == SQLITE_ROW) {
                        column_exists = (sqlite3_column_int(col_check, 0) > 0);
                    }
                    sqlite3_finalize(col_check);
                }

                if (!column_exists) {
                    // Add wallet_policy column
                    // Default to 'bip84' for existing wallets (safety - don't change existing behavior)
                    exec(db, "ALTER TABLE wallet_meta ADD COLUMN wallet_policy TEXT NOT NULL DEFAULT 'bip84'");
                    WLOG_INFO("Added wallet_policy column to wallet_meta (defaulting to 'bip84' for existing wallets)");
                } else {
                    WLOG_INFO("wallet_policy column already exists - skipping migration");
                }
            } else {
                WLOG_INFO("wallet_meta table does not exist yet - skipping wallet_policy migration");
            }
        }

        setUserVersion(db, 16);
        WLOG_INFO("Database migrated to schema version 16 with wallet_policy column");
    }

    if (version < 17) {
        // ═══════════════════════════════════════════════════════════════
        // Imported Descriptors: Add watch-only descriptor support
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 17: Adding imported_descriptors tables");

        // Create imported_descriptors table
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS imported_descriptors (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                descriptor TEXT NOT NULL UNIQUE,
                descriptor_type TEXT NOT NULL,
                internal INTEGER NOT NULL DEFAULT 0,
                active INTEGER NOT NULL DEFAULT 0,
                range_start INTEGER NOT NULL DEFAULT 0,
                range_end INTEGER NOT NULL DEFAULT 1000,
                next_index INTEGER NOT NULL DEFAULT 0,
                timestamp INTEGER,
                label TEXT,
                fingerprint TEXT,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");

        // Create indexes for imported_descriptors
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_descriptors_active ON imported_descriptors(active)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_descriptors_internal ON imported_descriptors(internal)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_descriptors_fingerprint ON imported_descriptors(fingerprint)");

        // Create imported_descriptor_addresses table
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS imported_descriptor_addresses (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                descriptor_id INTEGER NOT NULL REFERENCES imported_descriptors(id) ON DELETE CASCADE,
                address_index INTEGER NOT NULL,
                address TEXT NOT NULL UNIQUE,
                script_pubkey BLOB NOT NULL,
                key_id BLOB,
                internal_key_id BLOB,
                output_key_id BLOB,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                UNIQUE(descriptor_id, address_index)
            )
        )");

        // Create indexes for imported_descriptor_addresses
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_addresses_descriptor ON imported_descriptor_addresses(descriptor_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_addresses_address ON imported_descriptor_addresses(address)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_addresses_script ON imported_descriptor_addresses(script_pubkey)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_addresses_key_id ON imported_descriptor_addresses(key_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_imported_addresses_output_key_id ON imported_descriptor_addresses(output_key_id)");

        setUserVersion(db, 17);
        WLOG_INFO("Database migrated to schema version 17 with imported_descriptors tables");
    }

    if (version < 18) {
        // ═══════════════════════════════════════════════════════════════
        // Phase 2: Active Descriptor Support
        // Add signing_capability and metadata fields for descriptor activation
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 18: Adding active descriptor support");

        // Add signing_capability column (none/internal/external)
        exec(db, R"(
            ALTER TABLE imported_descriptors
            ADD COLUMN signing_capability TEXT NOT NULL DEFAULT 'none'
            CHECK(signing_capability IN ('none', 'internal', 'external'))
        )");

        // Add key origin fingerprint for policy validation
        exec(db, R"(
            ALTER TABLE imported_descriptors
            ADD COLUMN key_origin_fingerprint TEXT
        )");

        // Add derivation path prefix for BIP compliance check
        exec(db, R"(
            ALTER TABLE imported_descriptors
            ADD COLUMN derivation_path_prefix TEXT
        )");

        // Add activation timestamp for audit trail
        exec(db, R"(
            ALTER TABLE imported_descriptors
            ADD COLUMN activation_timestamp INTEGER
        )");

        // Add activated_by for accountability
        exec(db, R"(
            ALTER TABLE imported_descriptors
            ADD COLUMN activated_by TEXT
        )");

        setUserVersion(db, 18);
        WLOG_INFO("Database migrated to schema version 18 with active descriptor support");
    }

    if (version < 19) {
        // ═══════════════════════════════════════════════════════════════
        // Phase: Address Labels - System vs User Label Distinction
        // Add is_system_label column to track auto-generated labels (mining)
        // ═══════════════════════════════════════════════════════════════

        WLOG_INFO("Migrating database to version 19: Adding is_system_label column");

        // Check if column already exists before adding
        bool column_exists = false;
        sqlite3_stmt* check_stmt = nullptr;
        if (sqlite3_prepare_v2(db, "PRAGMA table_info(addresses)", -1, &check_stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(check_stmt) == SQLITE_ROW) {
                const char* col_name = reinterpret_cast<const char*>(sqlite3_column_text(check_stmt, 1));
                if (col_name && std::string(col_name) == "is_system_label") {
                    column_exists = true;
                    break;
                }
            }
            sqlite3_finalize(check_stmt);
        }

        if (!column_exists) {
            // Add is_system_label column (1 = auto-generated like "Coinbase block #123", 0 = user-set)
            exec(db, R"(
                ALTER TABLE addresses
                ADD COLUMN is_system_label INTEGER NOT NULL DEFAULT 0
            )");
            WLOG_INFO("Added is_system_label column to addresses table");
        } else {
            WLOG_INFO("Column is_system_label already exists, skipping");
        }

        setUserVersion(db, 19);
        WLOG_INFO("Database migrated to schema version 19 with system label tracking");
    }

    if (version < 20) {
        // Add birthday_height to wallet_meta for rescan optimization
        WLOG_INFO("Migrating database to version 20: Adding birthday_height to wallet_meta");

        bool has_column = false;
        sqlite3_stmt* pragma_stmt = nullptr;
        if (sqlite3_prepare_v2(db, "PRAGMA table_info(wallet_meta)", -1, &pragma_stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(pragma_stmt) == SQLITE_ROW) {
                const char* col = reinterpret_cast<const char*>(sqlite3_column_text(pragma_stmt, 1));
                if (col && std::string(col) == "birthday_height") {
                    has_column = true;
                    break;
                }
            }
            sqlite3_finalize(pragma_stmt);
        }

        if (!has_column) {
            exec(db, "ALTER TABLE wallet_meta ADD COLUMN birthday_height INTEGER");
            WLOG_INFO("Added birthday_height column to wallet_meta");
        }

        setUserVersion(db, 20);
        WLOG_INFO("Database migrated to schema version 20 with birthday_height");
    }

    if (version < 21) {
        // Normalize legacy mixed schema to per-wallet single-row semantics.
        // Older migrations created hd_seeds/encryption_metadata keyed by wallet_id.
        WLOG_INFO("Migrating database to version 21: Normalizing HD seed/encryption tables");

        if (tableExists(db, "hd_seeds") && !columnExists(db, "hd_seeds", "id")) {
            exec(db, "ALTER TABLE hd_seeds RENAME TO hd_seeds_legacy");
            exec(db, R"(
                CREATE TABLE IF NOT EXISTS hd_seeds (
                    id INTEGER PRIMARY KEY CHECK (id = 1),
                    encrypted_seed BLOB NOT NULL,
                    salt BLOB NOT NULL,
                    coin_type INTEGER NOT NULL DEFAULT 1448,
                    encryption_version INTEGER NOT NULL DEFAULT 1,
                    created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
                )
            )");

            const bool legacy_has_encryption_version = columnExists(db, "hd_seeds_legacy", "encryption_version");
            const bool legacy_has_wallet_id = columnExists(db, "hd_seeds_legacy", "wallet_id");
            std::string copy_hd_sql = legacy_has_encryption_version
                ? "INSERT OR REPLACE INTO hd_seeds (id, encrypted_seed, salt, coin_type, encryption_version, created_at) "
                  "SELECT 1, encrypted_seed, salt, COALESCE(coin_type, 1448), COALESCE(encryption_version, 1), "
                  "COALESCE(created_at, strftime('%s','now')) FROM hd_seeds_legacy"
                : "INSERT OR REPLACE INTO hd_seeds (id, encrypted_seed, salt, coin_type, encryption_version, created_at) "
                  "SELECT 1, encrypted_seed, salt, COALESCE(coin_type, 1448), 1, "
                  "COALESCE(created_at, strftime('%s','now')) FROM hd_seeds_legacy";
            if (legacy_has_wallet_id) {
                copy_hd_sql += " ORDER BY CASE WHEN wallet_id = 1 THEN 0 ELSE 1 END, wallet_id";
            }
            copy_hd_sql += " LIMIT 1";
            exec(db, copy_hd_sql.c_str());
            exec(db, "DROP TABLE hd_seeds_legacy");
            WLOG_INFO("Normalized hd_seeds to id=1 schema");
        }

        if (tableExists(db, "encryption_metadata") && !columnExists(db, "encryption_metadata", "id")) {
            exec(db, "ALTER TABLE encryption_metadata RENAME TO encryption_metadata_legacy");
            exec(db, R"(
                CREATE TABLE IF NOT EXISTS encryption_metadata (
                    id INTEGER PRIMARY KEY CHECK (id = 1),
                    encrypted INTEGER NOT NULL DEFAULT 0,
                    kdf TEXT NOT NULL DEFAULT 'argon2id',
                    kdf_iterations INTEGER,
                    kdf_memory_kb INTEGER,
                    kdf_parallelism INTEGER,
                    cipher TEXT NOT NULL DEFAULT 'AES-256-GCM',
                    salt BLOB,
                    nonce BLOB,
                    master_fingerprint BLOB,
                    created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                    updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
                )
            )");

            const bool legacy_has_wallet_id = columnExists(db, "encryption_metadata_legacy", "wallet_id");
            std::string copy_meta_sql =
                "INSERT OR REPLACE INTO encryption_metadata "
                "(id, encrypted, kdf, kdf_iterations, kdf_memory_kb, kdf_parallelism, cipher, salt, nonce, "
                "master_fingerprint, created_at, updated_at) "
                "SELECT 1, COALESCE(encrypted, 0), COALESCE(kdf, 'argon2id'), kdf_iterations, kdf_memory_kb, "
                "kdf_parallelism, COALESCE(cipher, 'AES-256-GCM'), salt, nonce, master_fingerprint, "
                "COALESCE(created_at, strftime('%s','now')), COALESCE(updated_at, strftime('%s','now')) "
                "FROM encryption_metadata_legacy";
            if (legacy_has_wallet_id) {
                copy_meta_sql += " ORDER BY CASE WHEN wallet_id = 1 THEN 0 ELSE 1 END, wallet_id";
            }
            copy_meta_sql += " LIMIT 1";
            exec(db, copy_meta_sql.c_str());
            exec(db, "DROP TABLE encryption_metadata_legacy");
            exec(db, "CREATE INDEX IF NOT EXISTS idx_encryption_encrypted ON encryption_metadata(encrypted)");
            WLOG_INFO("Normalized encryption_metadata to id=1 schema");
        }

        setUserVersion(db, 21);
        WLOG_INFO("Database migrated to schema version 21 with normalized wallet seed/encryption schema");
    }

    if (version < 22) {
        // ── settings table ──────────────────────────────────────────────
        // Needed by setSetting()/getSetting()/setMiningAddress().
        // wallet_schema.sql creates it, but the inline-fallback path
        // (used on iOS where the .sql file is not bundled) never did.
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS settings (
                key TEXT PRIMARY KEY,
                value TEXT,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");

        // ── sync_meta table + scan_complete column ──────────────────────
        // wallet_schema.sql omits sync_meta entirely; the v3 migration
        // creates it but without scan_complete.  Handle both cases.
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS sync_meta (
                id INTEGER PRIMARY KEY CHECK (id=1),
                last_scanned_height INTEGER NOT NULL DEFAULT 0,
                birth_height INTEGER NOT NULL DEFAULT 0,
                gap_limit INTEGER NOT NULL DEFAULT 20,
                scan_complete INTEGER NOT NULL DEFAULT 0,
                updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");
        exec(db, "INSERT OR IGNORE INTO sync_meta (id, birth_height, gap_limit) VALUES (1, 0, 20)");

        // If sync_meta already existed (from v3) but lacks scan_complete
        if (!columnExists(db, "sync_meta", "scan_complete")) {
            exec(db, "ALTER TABLE sync_meta ADD COLUMN scan_complete INTEGER NOT NULL DEFAULT 0");
        }

        // ── utxos.spent_txid / spent_height ─────────────────────────────
        // rescanBlockchain() marks UTXOs spent with txid + height for
        // reorg rollback.  The v5 migration that created utxos omitted them.
        if (!columnExists(db, "utxos", "spent_txid")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN spent_txid TEXT");
        }
        if (!columnExists(db, "utxos", "spent_height")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN spent_height INTEGER");
        }

        // ── utxos.confirmations ─────────────────────────────────────────
        // addUTXO comment documents this column; wallet_schema.sql has it.
        if (!columnExists(db, "utxos", "confirmations")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN confirmations INTEGER DEFAULT 0");
        }

        // ── Extra indexes that wallet_schema.sql provides ───────────────
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_spent_height ON utxos(is_spent, height)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_address ON utxos(address)");

        setUserVersion(db, 22);
        WLOG_INFO("Database migrated to schema version 22 with settings table, sync_meta.scan_complete, utxos spend-tracking columns");
    }

    if (version < 23) {
        // Normalize transactions table for per-wallet history:
        // - guarantee wallet_id column exists
        // - allow send/receive rows to coexist for same txid
        // - keep schema compatible with addTransaction()/listtransactions
        WLOG_INFO("Migrating database to version 23: Normalizing transactions table");

        const bool had_transactions = tableExists(db, "transactions");

        exec(db, "BEGIN IMMEDIATE");
        try {
            exec(db, R"(
                CREATE TABLE IF NOT EXISTS transactions_v23 (
                    id INTEGER PRIMARY KEY,
                    wallet_id INTEGER NOT NULL DEFAULT 1,
                    txid TEXT NOT NULL,
                    address TEXT NOT NULL DEFAULT '',
                    amount REAL NOT NULL DEFAULT 0,
                    confirmations INTEGER NOT NULL DEFAULT 0,
                    category TEXT NOT NULL DEFAULT 'unknown',
                    label TEXT,
                    time INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                    is_coinbase INTEGER NOT NULL DEFAULT 0,
                    height INTEGER NOT NULL DEFAULT 0,
                    UNIQUE(wallet_id, txid, address, category)
                )
            )");

            if (had_transactions) {
                const bool has_txid = columnExists(db, "transactions", "txid");
                if (has_txid) {
                    const bool has_wallet_id = columnExists(db, "transactions", "wallet_id");
                    const bool has_address = columnExists(db, "transactions", "address");
                    const bool has_amount = columnExists(db, "transactions", "amount");
                    const bool has_confirmations = columnExists(db, "transactions", "confirmations");
                    const bool has_category = columnExists(db, "transactions", "category");
                    const bool has_label = columnExists(db, "transactions", "label");
                    const bool has_time = columnExists(db, "transactions", "time");
                    const bool has_is_coinbase = columnExists(db, "transactions", "is_coinbase");
                    const bool has_height = columnExists(db, "transactions", "height");
                    const bool has_created_at = columnExists(db, "transactions", "created_at");

                    const std::string wallet_expr = has_wallet_id ? "COALESCE(wallet_id, 1)" : "1";
                    const std::string address_expr = has_address ? "COALESCE(address, '')" : "''";
                    const std::string amount_expr = has_amount ? "COALESCE(amount, 0)" : "0";
                    const std::string height_expr = has_height ? "COALESCE(height, 0)" : "0";
                    const std::string conf_fallback = "(CASE WHEN " + height_expr + " > 0 THEN 1 ELSE 0 END)";
                    const std::string conf_expr = has_confirmations
                        ? "COALESCE(confirmations, " + conf_fallback + ")"
                        : conf_fallback;
                    const std::string category_expr = has_category ? "COALESCE(category, 'unknown')" : "'unknown'";
                    const std::string label_expr = has_label ? "label" : "NULL";
                    const std::string time_expr = has_time
                        ? "COALESCE(time, strftime('%s','now'))"
                        : (has_created_at ? "COALESCE(created_at, strftime('%s','now'))" : "strftime('%s','now')");
                    const std::string coinbase_expr = has_is_coinbase ? "COALESCE(is_coinbase, 0)" : "0";

                    std::string copy_sql =
                        "INSERT OR IGNORE INTO transactions_v23 "
                        "(wallet_id, txid, address, amount, confirmations, category, label, time, is_coinbase, height) "
                        "SELECT " +
                        wallet_expr + ", txid, " + address_expr + ", " + amount_expr + ", " + conf_expr + ", " +
                        category_expr + ", " + label_expr + ", " + time_expr + ", " + coinbase_expr + ", " +
                        height_expr + " FROM transactions";
                    exec(db, copy_sql.c_str());
                } else {
                    WLOG_WARN("v23 migration: transactions table missing txid column, recreating history table empty");
                }

                exec(db, "DROP TABLE transactions");
            }

            exec(db, "ALTER TABLE transactions_v23 RENAME TO transactions");
            exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_wallet_id ON transactions(wallet_id)");
            exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_address ON transactions(address)");
            exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_category ON transactions(category)");
            exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_time ON transactions(time DESC)");
            exec(db, "CREATE INDEX IF NOT EXISTS idx_transactions_height ON transactions(height)");

            exec(db, "COMMIT");
        } catch (...) {
            exec(db, "ROLLBACK");
            throw;
        }

        setUserVersion(db, 23);
        WLOG_INFO("Database migrated to schema version 23 with normalized transactions table");
    }

    if (version < 24) {
        // ── Harden utxos schema ──────────────────────────────────────────
        // The v5 migration uses CREATE TABLE IF NOT EXISTS, so if
        // another code path (e.g. reference/database.cpp) already created
        // the utxos table with a simpler schema, wallet_id and other
        // columns required by getBalance() are silently missing.
        // This migration guarantees every required column exists.
        WLOG_INFO("Migrating database to version 24: Hardening utxos schema");

        if (!columnExists(db, "utxos", "wallet_id")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN wallet_id INTEGER NOT NULL DEFAULT 1");
            WLOG_WARN("v24: Added missing wallet_id column to utxos table");
        }
        if (!columnExists(db, "utxos", "address")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN address TEXT NOT NULL DEFAULT ''");
        }
        if (!columnExists(db, "utxos", "is_spent")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN is_spent INTEGER NOT NULL DEFAULT 0");
        }
        if (!columnExists(db, "utxos", "is_mature")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN is_mature INTEGER NOT NULL DEFAULT 0");
        }
        if (!columnExists(db, "utxos", "is_coinbase")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN is_coinbase INTEGER NOT NULL DEFAULT 0");
        }
        if (!columnExists(db, "utxos", "created_at")) {
            exec(db, "ALTER TABLE utxos ADD COLUMN created_at INTEGER NOT NULL DEFAULT 0");
        }

        // Ensure indexes exist (safe with IF NOT EXISTS)
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_wallet_id ON utxos(wallet_id)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_spent ON utxos(is_spent)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_utxos_wallet_spent_height ON utxos(wallet_id, is_spent, height)");

        setUserVersion(db, 24);
        WLOG_INFO("Database migrated to schema version 24: utxos schema hardened");
    }

    if (version < 25) {
        // v7: legacy purpose-77 subtree typo cleanup is a no-op on fresh
        // wallets, kept only to bump the schema version on any pre-v7 wallet DB
        // a user might import. Original migration removed; coin type changed to 1448.
        setUserVersion(db, 25);
        WLOG_INFO("Database migrated to schema version 25 (no-op for v7 fresh wallets)");
    }

    if (version < 26) {
        // Profile-v1 covenant recovery records contain public construction
        // data only: checksummed descriptor, derived scriptPubKey, lineage,
        // and an operator label. The script is also registered in
        // watch_scripts by storeCovenantDescriptor().
        exec(db, R"(
            CREATE TABLE IF NOT EXISTS covenant_descriptors (
                descriptor_id TEXT PRIMARY KEY,
                profile TEXT NOT NULL CHECK(profile IN ('ctv', 'ccv')),
                descriptor TEXT NOT NULL UNIQUE,
                script_pubkey BLOB NOT NULL,
                label TEXT NOT NULL DEFAULT '',
                parent_descriptor_id TEXT,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");
        exec(db, "CREATE UNIQUE INDEX IF NOT EXISTS idx_covenant_descriptors_script ON covenant_descriptors(script_pubkey)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_covenant_descriptors_profile ON covenant_descriptors(profile)");
        exec(db, "CREATE INDEX IF NOT EXISTS idx_covenant_descriptors_parent ON covenant_descriptors(parent_descriptor_id)");
        setUserVersion(db, 26);
        WLOG_INFO("Database migrated to schema version 26 with covenant recovery descriptors");
    }

    if (version < 27) {
        // Expand the closed profile discriminator without weakening any of
        // the descriptor/script uniqueness guarantees introduced in v26.
        exec(db, R"(
            CREATE TABLE covenant_descriptors_v27 (
                descriptor_id TEXT PRIMARY KEY,
                profile TEXT NOT NULL CHECK(profile IN ('ctv', 'ccv', 'vault')),
                descriptor TEXT NOT NULL UNIQUE,
                script_pubkey BLOB NOT NULL,
                label TEXT NOT NULL DEFAULT '',
                parent_descriptor_id TEXT,
                created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))
            )
        )");
        exec(db, R"(
            INSERT INTO covenant_descriptors_v27
            SELECT descriptor_id, profile, descriptor, script_pubkey, label,
                   parent_descriptor_id, created_at
            FROM covenant_descriptors
        )");
        exec(db, "DROP TABLE covenant_descriptors");
        exec(db, "ALTER TABLE covenant_descriptors_v27 RENAME TO covenant_descriptors");
        exec(db, "CREATE UNIQUE INDEX idx_covenant_descriptors_script ON covenant_descriptors(script_pubkey)");
        exec(db, "CREATE INDEX idx_covenant_descriptors_profile ON covenant_descriptors(profile)");
        exec(db, "CREATE INDEX idx_covenant_descriptors_parent ON covenant_descriptors(parent_descriptor_id)");
        setUserVersion(db, 27);
        WLOG_INFO("Database migrated to schema version 27 with personal vault descriptors");
    }
}

std::vector<std::string> WalletManager::listWallets() const {
    std::vector<std::string> wallets;

    if (!registry_db_) {
        WLOG_ERR("Registry database not open");
        return wallets;
    }

    sqlite3_stmt* stmt;
    const char* sql = "SELECT name FROM wallets ORDER BY name";

    int rc = sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        throw std::runtime_error("Failed to prepare wallet list query: " + std::string(sqlite3_errmsg(registry_db_)));
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        // SEATBELT: Validate wallet name before use
        if (!name || strlen(name) == 0) {
            logCorruptRow("wallets", "name", "NULL or empty wallet name");
            continue;  // Skip this row, continue with others
        }
        wallets.emplace_back(name);
    }

    sqlite3_finalize(stmt);
    return wallets;
}

std::string WalletManager::getMostRecentlyOpenedWallet() const {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (!registry_db_) {
        WLOG_ERR("Registry database not open");
        return "";
    }

    {
        sqlite3_stmt* raw = nullptr;
        const int prepared = sqlite3_prepare_v2(registry_db_,
            "SELECT w.name FROM wallet_selection s LEFT JOIN wallets w ON w.id=s.wallet_id "
            "WHERE s.singleton=1", -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> selection(raw, sqlite3_finalize);
        if (prepared != SQLITE_OK) throw std::runtime_error("Wallet selection read unavailable");
        const int rc = sqlite3_step(selection.get());
        if (rc == SQLITE_ROW) {
            const auto* bytes = sqlite3_column_text(selection.get(), 0);
            const int size = sqlite3_column_bytes(selection.get(), 0);
            if (sqlite3_column_type(selection.get(), 0) != SQLITE_TEXT || !bytes ||
                size <= 0 || std::memchr(bytes, 0, size))
                throw std::runtime_error("Wallet selection target invalid");
            const std::string name(reinterpret_cast<const char*>(bytes), size);
            if (sqlite3_step(selection.get()) != SQLITE_DONE)
                throw std::runtime_error("Wallet selection read incomplete");
            return name;
        }
        if (rc != SQLITE_DONE) throw std::runtime_error("Wallet selection read failed");
    }

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT name FROM wallets "
        "WHERE last_opened IS NOT NULL "
        "ORDER BY last_opened DESC, name ASC "
        "LIMIT 1";

    if (sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        WLOG_ERR("Failed to prepare last-opened wallet query");
        return "";
    }

    std::string wallet_name;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (name && strlen(name) > 0) {
            wallet_name = name;
        } else {
            logCorruptRow("wallets", "name", "NULL or empty wallet name in last_opened query");
        }
    }

    sqlite3_finalize(stmt);
    return wallet_name;
}

bool WalletManager::exists(const std::string& name) const {
    if (!registry_db_) {
        WLOG_ERR("Registry database not open");
        return false;
    }

    sqlite3_stmt* stmt;
    const char* sql = "SELECT 1 FROM wallets WHERE name = ? LIMIT 1";

    int rc = sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_STATIC);
    bool found = (sqlite3_step(stmt) == SQLITE_ROW);

    sqlite3_finalize(stmt);
    return found;
}

WalletManager::GeneratedBip39Identity::~GeneratedBip39Identity() {
    secureClearString(mnemonic_);
    secureClearBytes(seed_);
}

WalletManager::GeneratedBip39Identity WalletManager::GenerateBip39Identity(
    int word_count, const std::string& passphrase) {
    bip39::WordCount words;
    switch (word_count) {
    case 12: words = bip39::WordCount::Words12; break;
    case 15: words = bip39::WordCount::Words15; break;
    case 18: words = bip39::WordCount::Words18; break;
    case 21: words = bip39::WordCount::Words21; break;
    case 24: words = bip39::WordCount::Words24; break;
    default: throw std::invalid_argument("Invalid BIP39 word count");
    }
    GeneratedBip39Identity identity;
    identity.mnemonic_ = bip39::Generate(words);
    if (identity.mnemonic_.empty() ||
        !bip39::MnemonicToSeed(identity.mnemonic_, passphrase, identity.seed_) ||
        identity.seed_.size() != 64)
        throw std::runtime_error("Failed to generate BIP39 identity");
    return identity;
}

void WalletManager::createFromGeneratedBip39(const std::string& name,
    GeneratedBip39Identity&& identity, const std::string& passphrase,
    std::optional<uint32_t> fresh_birth_height) {
    // Consume the generated identity. A moved-from or reused ticket cannot
    // authorize a second initialization, and recovery has no ticket constructor.
    GeneratedBip39Identity owned(std::move(identity));
    secureClearString(identity.mnemonic_);
    secureClearBytes(identity.seed_);
    std::vector<uint8_t> check;
    const bool matches = bip39::MnemonicToSeed(owned.mnemonic_, passphrase, check) &&
                         ConstantTimeEqual(check, owned.seed_) && check.size() == 64;
    secureClearBytes(check);
    if (!matches) throw std::runtime_error("Generated BIP39 identity unavailable or mismatched");
    createWithInitialSeed(name, owned.seed_, &owned.mnemonic_, passphrase, InitialSeedKind::Generated,
                          fresh_birth_height);
}

void WalletManager::create(const std::string& name) {
    std::vector<uint8_t> seed(64);
    if (!CF_GenerateRandomBytes(seed.data(), seed.size())) {
        throw std::runtime_error("Failed to generate initial HD wallet seed");
    }
    try {
        createWithInitialSeed(name, seed, nullptr, "", InitialSeedKind::Generated);
    } catch (...) {
        secureClearBytes(seed);
        throw;
    }
    secureClearBytes(seed);
}

void WalletManager::createFromBip39(const std::string& name,
                                    const std::string& mnemonic,
                                    const std::string& bip39_passphrase,
                                    bool skip_checksum) {
    if (!skip_checksum && !bip39::ValidateMnemonic(mnemonic)) {
        throw std::invalid_argument("Invalid BIP39 mnemonic");
    }
    std::vector<uint8_t> seed;
    if (!bip39::MnemonicToSeed(mnemonic, bip39_passphrase, seed, skip_checksum) || seed.size() != 64) {
        secureClearBytes(seed);
        throw std::runtime_error("Failed to derive BIP39 wallet seed");
    }
    try {
        createWithInitialSeed(name, seed, skip_checksum ? nullptr : &mnemonic, bip39_passphrase, InitialSeedKind::Recovered);
    } catch (...) {
        secureClearBytes(seed);
        throw;
    }
    secureClearBytes(seed);
}

std::optional<std::vector<uint8_t>> WalletManager::ReadOwnSeed(const std::string& password) {
    return loadMasterSeed(isWalletEncrypted() ? password : "");
}

void WalletManager::createFromSeed(const std::string& name, const std::vector<uint8_t>& seed) {
    createWithInitialSeed(name, seed, nullptr, "", InitialSeedKind::Recovered);
}

void WalletManager::createWithInitialSeed(
    const std::string& name,
    const std::vector<uint8_t>& initial_master_seed,
    const std::string* authoritative_mnemonic,
    const std::string& bip39_passphrase, InitialSeedKind kind,
    std::optional<uint32_t> fresh_birth_height) {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    // #939: a v3 node enrolls every identity through the native route. A
    // generated identity may seal a fresh birth that skips the genesis
    // replay; a restored seed never does (below), so its enrollment replays
    // the full history, and Orchard account 0 is recovered from the v3 source.
    if (fresh_birth_height && kind != InitialSeedKind::Generated)
        throw std::logic_error("Only a generated identity can seal a fresh birth height");
    if (database_leases_ != 0) throw std::logic_error("Cannot create a wallet during database delivery");
    if (initial_master_seed.size() != 64) {
        throw std::invalid_argument("Initial wallet seed must be exactly 64 bytes");
    }
    const std::string cleanName = sanitize(name);
    if (cleanName.empty()) {
        throw std::invalid_argument("Invalid wallet name");
    }

    WLOG_INFO("[CREATE] Creating per-wallet database for: " + cleanName);

    if (exists(cleanName)) {
        throw std::runtime_error("Wallet already exists: " + cleanName);
    }

    // ═══════════════════════════════════════════════════════════════
    // Per-Wallet DB Architecture: Create wallet_<name>.db file
    // ═══════════════════════════════════════════════════════════════

    // Build wallet database path
    std::filesystem::path walletPath = dataDir_ / "wallets" / dinero::wallet::Utf8Path("wallet_" + cleanName + ".db");
    std::string walletPathStr = dinero::wallet::Utf8String(walletPath);

    WLOG_INFO("[CREATE] Wallet database path: " + walletPathStr);

    // Check if wallet file already exists (shouldn't happen due to exists() check)
    if (std::filesystem::exists(walletPath)) {
        throw std::runtime_error("Wallet database file already exists: " + walletPathStr);
    }

    // Stores an older version's delete left under this name would be taken
    // over by the new wallet (its keys and notes would show up in it). Move
    // them aside, kept, before creating anything; refuse if that fails.
    if (const size_t moved = dinero::wallet::MoveWalletStoresAside(walletPath.parent_path(), cleanName).moved.size()) {
        WLOG_WARN("[CREATE] Moved " + std::to_string(moved) + " file(s) an earlier wallet named '" + cleanName +
                  "' left behind to wallets/leftover/");
    }

    // Create new wallet database
    sqlite3* new_wallet_db = nullptr;
    {
#ifndef _WIN32
        // Ensure newly created wallet files default to owner-only permissions.
        ScopedUmask restrictive_umask(0077);
#endif
        auto opened = open_sqlite(walletPathStr);
        if (opened.rc != SQLITE_OK) {
            throw std::runtime_error("Cannot create wallet database: " + opened.errmsg);
        }
        new_wallet_db = opened.db;
    }

    WLOG_INFO("[CREATE] Wallet database file created");

#ifndef _WIN32
    bool adjusted = false;
    std::string perm_error;
    if (!EnsurePathPermissions(walletPath.parent_path(), 0700, &adjusted, &perm_error)) {
        sqlite3_close(new_wallet_db);
        throw std::runtime_error("Failed to secure wallet directory: " + perm_error);
    }
    if (adjusted) {
        WLOG_WARN("[CREATE] Auto-corrected wallet directory permissions to 0700: " +
                  walletPath.parent_path().string());
    }

    adjusted = false;
    if (!EnsurePathPermissions(walletPath, 0600, &adjusted, &perm_error)) {
        sqlite3_close(new_wallet_db);
        throw std::runtime_error("Failed to secure wallet database file: " + perm_error);
    }
    if (adjusted) {
        WLOG_WARN("[CREATE] Auto-corrected wallet DB file permissions to 0600: " + walletPathStr);
    }
#endif

    try {
        auto applyInlineSchemaFallback = [&]() {
            WLOG_WARN("[CREATE] Using inline schema fallback (migrations will expand to latest)");

            // Enable foreign keys and WAL mode
            exec(new_wallet_db, "PRAGMA foreign_keys = ON");
            exec(new_wallet_db, "PRAGMA journal_mode = WAL");
            exec(new_wallet_db, "PRAGMA trusted_schema = OFF");

            // Create essential tables (minimal schema for now - full schema in wallet_schema.sql)
            exec(new_wallet_db, R"(
                CREATE TABLE IF NOT EXISTS wallet_meta (
                    id INTEGER PRIMARY KEY CHECK (id = 1),
                    name TEXT NOT NULL,
                    network TEXT NOT NULL DEFAULT 'mainnet',
                    encrypted INTEGER NOT NULL DEFAULT 0,
                    fingerprint BLOB,
                    wallet_policy TEXT NOT NULL DEFAULT 'bip86',
                    birthday_height INTEGER,
                    created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),
                    version INTEGER NOT NULL DEFAULT 1
                )
            )");

            // Insert wallet metadata
            sqlite3_stmt* meta_stmt = nullptr;
            const char* meta_sql = "INSERT INTO wallet_meta (id, name, network, wallet_policy) VALUES (1, ?, 'mainnet', 'bip86')";
            if (sqlite3_prepare_v2(new_wallet_db, meta_sql, -1, &meta_stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(meta_stmt, 1, cleanName.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(meta_stmt);
                sqlite3_finalize(meta_stmt);
            }
        };

        const std::string schema_path = resolveWalletSchemaPath();
        if (schema_path.empty()) {
            WLOG_WARN("[CREATE] No wallet schema file found in runtime search paths");
            applyInlineSchemaFallback();
        } else {
            WLOG_INFO("[CREATE] Applying schema from: " + schema_path);
            std::ifstream schemaFile(schema_path);
            if (!schemaFile.is_open()) {
                WLOG_WARN("[CREATE] Cannot open wallet schema file: " + schema_path);
                applyInlineSchemaFallback();
            } else {
                std::stringstream buffer;
                buffer << schemaFile.rdbuf();
                std::string schemaSql = buffer.str();
                schemaFile.close();

                // Execute the schema SQL
                char* errMsg = nullptr;
                if (sqlite3_exec(new_wallet_db, schemaSql.c_str(), nullptr, nullptr, &errMsg) != SQLITE_OK) {
                    std::string error = errMsg ? errMsg : "Unknown error";
                    sqlite3_free(errMsg);
                    throw std::runtime_error("Failed to apply wallet schema: " + error);
                }
                WLOG_INFO("[CREATE] Schema applied successfully");

                // Set schema version to 11 (wallet_schema.sql contains latest schema)
                setUserVersion(new_wallet_db, 11);

                // Insert wallet metadata
                sqlite3_stmt* meta_stmt = nullptr;
                const char* meta_sql = "INSERT OR REPLACE INTO wallet_meta (id, name, network) VALUES (1, ?, 'mainnet')";
                if (sqlite3_prepare_v2(new_wallet_db, meta_sql, -1, &meta_stmt, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(meta_stmt, 1, cleanName.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_step(meta_stmt);
                    sqlite3_finalize(meta_stmt);
                }
            }
        }

        // Run schema migrations to upgrade to latest version (only if needed)
        migrate(new_wallet_db);

        // Checkpoint WAL to ensure all changes are persisted to disk
        exec(new_wallet_db, "PRAGMA wal_checkpoint(FULL)");

        sqlite3* previous_db = db_;
        std::string previous_current = current_;
        int previous_wallet_id = current_wallet_id_;
        bool previous_encrypted = wallet_encrypted_;
        bool previous_locked = wallet_locked_;
        std::vector<uint8_t> previous_master_seed = master_seed_;

        try {
            AdvanceDatabaseSession();
            db_ = new_wallet_db;
            current_ = cleanName;
            current_wallet_id_ = kOpenWalletId;
            wallet_encrypted_ = false;
            wallet_locked_ = false;
            ensureWalletIdentityRow();

            struct Secret {
                std::string value;
                ~Secret() { secureClearString(value); }
            } owner_key{InitialOwnerKey(initial_master_seed)}, owner_plain;
            std::string identity;
            { auto lease = AcquireDatabaseLease(); identity = lease->EnsureDeliveryIdentity(); }
            owner_plain.value = "DNI02";
            owner_plain.value.push_back(kind == InitialSeedKind::Generated ? 1 : 0);
            if (identity.size() != 71 || identity.substr(0,7) != "DNWI01:")
                throw std::runtime_error("Initial wallet identity invalid");
            owner_plain.value += identity.substr(7);
            if (kind == InitialSeedKind::Generated) {
                std::array<uint8_t, 32> pq{};
                struct ClearPq { std::array<uint8_t,32>& value;
                    ~ClearPq() { OPENSSL_cleanse(value.data(),value.size()); } } clear_pq{pq};
                if (RAND_bytes(pq.data(), pq.size()) != 1)
                    throw std::runtime_error("Initial PQ master generation failed");
                owner_plain.value.append(reinterpret_cast<const char*>(pq.data()), pq.size());
                OPENSSL_cleanse(pq.data(), pq.size());
            }
            const auto sealed = encryptData(owner_plain.value, owner_key.value);
            const auto owner = util::hex(std::vector<uint8_t>(sealed.begin(), sealed.end()));
            if (!storeMasterSeedOwned(initial_master_seed, "", false, &owner, kind)) {
                throw std::runtime_error("Failed to persist initial HD wallet seed");
            }
            if (fresh_birth_height) {
                char height[9];
                std::snprintf(height, sizeof(height), "%08x", *fresh_birth_height);
                struct Key { std::string value; ~Key() { secureClearString(value); } }
                    birth_key{FreshBirthKey(initial_master_seed)};
                const auto sealed_birth = encryptData("DNFB01" + identity.substr(7) + height,
                                                      birth_key.value);
                sqlite3_stmt* stmt = nullptr;
                if (sqlite3_prepare_v2(db_, "INSERT INTO settings (key, value, updated_at) "
                        "VALUES (?, ?, strftime('%s','now'))", -1, &stmt, nullptr) != SQLITE_OK)
                    throw std::runtime_error("Failed to prepare fresh birth record");
                const auto hex = util::hex(std::vector<uint8_t>(sealed_birth.begin(), sealed_birth.end()));
                sqlite3_bind_text(stmt, 1, kFreshBirthSetting, -1, SQLITE_STATIC);
                sqlite3_bind_text(stmt, 2, hex.c_str(), -1, SQLITE_TRANSIENT);
                const int rc = sqlite3_step(stmt);
                sqlite3_finalize(stmt);
                if (rc != SQLITE_DONE) throw std::runtime_error("Failed to persist fresh birth record");
            }
            if (authoritative_mnemonic) {
                std::string recovery_error;
                if (!storeAuthoritativeBip39Mnemonic(
                        *authoritative_mnemonic, bip39_passphrase, &recovery_error)) {
                    throw std::runtime_error(
                        "Failed to persist initial BIP39 recovery material: " + recovery_error);
                }
            }
        } catch (...) {
            AdvanceDatabaseSession();
            db_ = previous_db;
            current_ = previous_current;
            current_wallet_id_ = previous_wallet_id;
            wallet_encrypted_ = previous_encrypted;
            wallet_locked_ = previous_locked;
            master_seed_ = previous_master_seed;
            secureClearBytes(previous_master_seed);
            throw;
        }

        AdvanceDatabaseSession();
        db_ = previous_db;
        current_ = previous_current;
        current_wallet_id_ = previous_wallet_id;
        wallet_encrypted_ = previous_encrypted;
        wallet_locked_ = previous_locked;
        master_seed_ = previous_master_seed;
        secureClearBytes(previous_master_seed);

        // Close the wallet DB (will be reopened by open())
        sqlite3_close(new_wallet_db);
        new_wallet_db = nullptr;

        // Register wallet in registry
        std::vector<uint8_t> empty_fingerprint; // Will be set later during HD wallet creation
        if (!registerWalletInRegistry(cleanName, walletPathStr, "mainnet", false, empty_fingerprint)) {
            throw std::runtime_error("Failed to register wallet in registry");
        }

        WLOG_INFO("[CREATE] ✅ Wallet created successfully: " + cleanName);

        // Automatically open the newly created wallet
        open(cleanName);

        if (!HaveMasterSeed()) {
            throw std::runtime_error("Invariant violation: new wallet opened without initialized HD master seed");
        }

        g_logger.info("Created wallet: " + cleanName);

    } catch (...) {
        // Cleanup on error
        if (new_wallet_db) {
            sqlite3_close(new_wallet_db);
        }
        // Remove wallet file if creation failed
        if (std::filesystem::exists(walletPath)) {
            std::filesystem::remove(walletPath);
        }
        throw;
    }
}

void WalletManager::open(const std::string& name) {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (database_leases_ != 0) throw std::logic_error("Cannot switch wallet during database delivery");
    WLOG_INFO("[OPEN] Opening wallet: " + name);

    // Check if wallet exists in registry
    if (!exists(name)) {
        throw std::runtime_error("Wallet not found in registry: " + name);
    }

    // Get wallet path from registry
    std::string walletPath = getWalletPathFromRegistry(name);
    if (walletPath.empty()) {
        throw std::runtime_error("Wallet path not found in registry: " + name);
    }

    WLOG_INFO("[OPEN] Wallet database path: " + walletPath);

    // On iOS the app container UUID changes on reinstall/rebuild. The old
    // container can remain readable briefly, so "stored path still exists" is
    // NOT evidence that it belongs to the current app container. Prefer the
    // canonical wallet file under the current dataDir_ whenever it exists and
    // repair the registry even if the stale absolute path also still exists.
    const std::filesystem::path expected =
        dataDir_ / "wallets" / dinero::wallet::Utf8Path("wallet_" + name + ".db");
    if (std::filesystem::exists(expected) &&
        dinero::wallet::Utf8Path(walletPath).lexically_normal() != expected.lexically_normal()) {
        WLOG_WARN("[OPEN] Registry path belongs to an old data directory; repairing to: " +
                  dinero::wallet::Utf8String(expected));
        walletPath = dinero::wallet::Utf8String(expected);
        updateWalletPathInRegistry(name, walletPath);
    } else if (!std::filesystem::exists(dinero::wallet::Utf8Path(walletPath))) {
        throw std::runtime_error("Wallet database file not found: " + walletPath);
    }

    // From this point even a failed open may replace or clear the selection.
    AdvanceDatabaseSession();
    // Close current wallet if open
    if (db_) {
        WLOG_INFO("[OPEN] Closing currently open wallet: " + current_);
        close();
    }

    // Open the wallet database file
    auto opened = open_sqlite(walletPath);
    if (opened.rc != SQLITE_OK) {
        throw std::runtime_error("Cannot open wallet database: " + opened.errmsg);
    }
    db_ = opened.db;

    WLOG_INFO("[OPEN] Wallet database opened successfully");

    // Log database state
    DbProbe::afterOpen(db_, walletPath);
    attachSqliteTrace(db_);

    // Initialize database (sets PRAGMAs, runs health checks), then reject
    // stale pre-v7 descriptor/path metadata before this wallet is considered loaded.
    try {
        initializeDatabase();
        assertNoRetiredLegacyCoinTypeInWalletDatabase(name);
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }

    // Set current wallet
    current_ = name;
    current_wallet_id_ = kOpenWalletId;

    // Update last_opened in registry
    updateLastOpened(name);

    // Load blockchain height from database
    loadBlockchainHeight();

    // Check encryption status from encryption_metadata table
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT encrypted FROM encryption_metadata WHERE id = 1 LIMIT 1";

    wallet_encrypted_ = false;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            wallet_encrypted_ = (sqlite3_column_int(stmt, 0) == 1);
        }
        sqlite3_finalize(stmt);
    }

    wallet_locked_ = wallet_encrypted_;  // Start locked if encrypted

    g_logger.info("[WALLET OPEN DEBUG] wallet_encrypted_ = " +
                  std::string(wallet_encrypted_ ? "true" : "false") +
                  ", wallet_locked_ = " +
                  std::string(wallet_locked_ ? "true" : "false"));

    if (wallet_encrypted_) {
        g_logger.info("Opened encrypted wallet (locked): " + name);
        g_logger.info("[WALLET OPEN DEBUG] Wallet is ENCRYPTED and LOCKED");
    } else {
        g_logger.info("Opened unencrypted wallet: " + name);
        g_logger.info("[WALLET OPEN DEBUG] Wallet is UNENCRYPTED, attempting to load master seed...");

        // For unencrypted wallets, load the master seed immediately
        auto seed_opt = loadMasterSeed("");  // Empty passphrase for unencrypted
        if (seed_opt) {
            master_seed_ = seed_opt.value();
            g_logger.info("[WALLET OPEN DEBUG] SUCCESS: Loaded master seed (" +
                          std::to_string(master_seed_.size()) + " bytes)");
            WLOG_INFO("✅ Auto-loaded HD master seed for unencrypted wallet");
            // No P2MR master is issued here: opening a wallet writes nothing.
            // See ensureRecoveredPqMaster.
        } else {
            g_logger.error("[WALLET OPEN DEBUG] FAILED: loadMasterSeed(\"\") returned nullopt");
            WLOG_WARN("No HD master seed found (wallet may not be HD wallet)");
        }
    }

    // Primary addresses are computed lazily on first getPrimaryAddress() call
    // (via wallet.getinfo). Not done here to avoid blocking wallet.create flow.

    WLOG_INFO("[OPEN] ✅ Wallet opened successfully: " + name);

    // Initialize Lightning for this wallet - DISABLED: Lightning is standalone
    // if (lightning_service_) {
    //     if (!lightning_service_->InitForWallet(this)) {
    //         g_logger.warning("⚡ Failed to initialize Lightning for wallet: " + name + " (non-fatal)");
    //     }
    // }
}

namespace {
// The notice a node keeps in a wallet whose records it set aside
// (runtime_index_delivery.cpp WriteRecoverySetAsideNotice) is JSON naming
// two files "wallet_<name>.db.<...>". JSON escaping there is per character,
// so the escaped old prefix is a prefix of each escaped name.
std::string NoticeJsonPrefix(const std::string& value) {
    std::string out = "\"";
    for (const unsigned char c : value) {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 0x20) { char hex[8]; std::snprintf(hex, sizeof(hex), "\\u%04x", c); out += hex; }
        else out += char(c);
    }
    return out;  // no closing quote: a prefix
}

struct NoticeDb {
    sqlite3* db = nullptr;
    explicit NoticeDb(const std::filesystem::path& file) {
        if (sqlite3_open_v2(dinero::wallet::Utf8String(file).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
            throw std::runtime_error(db ? sqlite3_errmsg(db) : "cannot open the wallet");
        sqlite3_busy_timeout(db, 5000);
    }
    ~NoticeDb() { if (db) sqlite3_close(db); }
    bool HasColumn() {
        sqlite3_stmt* q = nullptr;
        bool found = false;
        if (sqlite3_prepare_v2(db, "PRAGMA table_info(wallet_meta)", -1, &q, nullptr) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
        int rc;
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(q, 1));
            found |= name && std::string(name) == "recovery_set_aside_notice";
        }
        sqlite3_finalize(q);
        if (rc != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(db));
        return found;
    }
    std::optional<std::string> Read() {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT recovery_set_aside_notice FROM wallet_meta WHERE id=1", -1, &q, nullptr) !=
            SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
        std::optional<std::string> out;
        const int rc = sqlite3_step(q);
        if (rc == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_TEXT)
            out = std::string(reinterpret_cast<const char*>(sqlite3_column_text(q, 0)), size_t(sqlite3_column_bytes(q, 0)));
        sqlite3_finalize(q);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(db));
        return out;
    }
    void Write(const std::string& notice) {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE wallet_meta SET recovery_set_aside_notice=? WHERE id=1", -1, &q, nullptr) !=
            SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
        sqlite3_bind_text(q, 1, notice.c_str(), int(notice.size()), SQLITE_TRANSIENT);
        const int rc = sqlite3_step(q);
        sqlite3_finalize(q);
        if (rc != SQLITE_DONE || sqlite3_changes(db) != 1) throw std::runtime_error(sqlite3_errmsg(db));
    }
};

// Renames the two files the notice names from old_db.<...> to new_db.<...>.
// Returns the notice as it was when it changed, nothing when there was none
// to change. Throws if the wallet cannot be read or written.
std::optional<std::string> RenameSetAsideNotice(const std::filesystem::path& wallet_file, const std::string& old_db,
                                                const std::string& new_db) {
    NoticeDb wallet(wallet_file);
    if (!wallet.HasColumn()) return std::nullopt;
    const auto before = wallet.Read();
    if (!before) return std::nullopt;
    std::string after = *before;
    bool changed = false;
    for (const char* key : {"\"file\":", "\"backup\":"}) {
        const std::string from = key + NoticeJsonPrefix(old_db + "."), to = key + NoticeJsonPrefix(new_db + ".");
        const auto at = after.find(from);
        if (at == std::string::npos) continue;
        after.replace(at, from.size(), to);
        changed = true;
    }
    if (!changed) return std::nullopt;
    wallet.Write(after);
    return before;
}

void WriteSetAsideNoticeText(const std::filesystem::path& wallet_file, const std::string& notice) {
    NoticeDb wallet(wallet_file);
    wallet.Write(notice);
}
}  // namespace

void WalletManager::rename(const std::string& oldName, const std::string& newName) {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (database_leases_ != 0) throw std::logic_error("Cannot rename wallet during database delivery");
    if (!registry_db_) throw std::runtime_error("Wallet registry not available");
    const std::string cleanNewName = sanitize(newName);
    if (cleanNewName.empty()) {
        throw std::invalid_argument("Invalid new wallet name");
    }
    if (!exists(oldName)) {
        throw std::runtime_error("Wallet not found: " + oldName);
    }
    if (cleanNewName == oldName) {
        throw std::invalid_argument("The wallet is already named " + oldName);
    }
    // The open wallet's files are held open and its name is bound into
    // sessions and stores; rename only a wallet that is not open.
    if (current_ == oldName) {
        throw std::runtime_error("Wallet '" + oldName + "' is open; open another wallet before renaming it");
    }
    if (exists(cleanNewName)) {
        throw std::runtime_error("Wallet already exists: " + cleanNewName);
    }

    // Everything stored under the name: the wallet database, the p2mr key
    // store and the shielded note store, each with its SQLite side files.
    const std::filesystem::path dir = dataDir_ / "wallets";
    const auto files_for = [&](const std::string& name) {
        std::vector<std::filesystem::path> out;
        for (const std::string& stem : {"wallet_" + name + ".db", "v7_p2mr_" + name + ".sqlite",
                                        "shielded_notes_" + name + ".sqlite"}) {
            for (const char* suffix : {"", "-wal", "-shm", "-journal"}) out.push_back(dir / dinero::wallet::Utf8Path(stem + suffix));
        }
        return out;
    };
    // A path that cannot be checked counts as present.
    const auto present = [](const std::filesystem::path& p) {
        std::error_code ec;
        const bool exists_now = std::filesystem::exists(p, ec);
        return exists_now || static_cast<bool>(ec);
    };
    std::vector<std::filesystem::path> from = files_for(oldName);
    std::vector<std::filesystem::path> to = files_for(cleanNewName);
    if (!present(from.front())) {
        throw std::runtime_error("Wallet file for '" + oldName + "' is not in the wallets folder; it cannot be renamed");
    }
    // The copies a node kept when it trimmed this wallet to its chain move
    // with it, under the new name; the notice in the wallet names them there.
    const std::string old_db = "wallet_" + oldName + ".db", new_db = "wallet_" + cleanNewName + ".db";
    for (const auto& copy : dinero::wallet::SetAsideCopiesOf(dir, oldName)) {
        const std::string file = dinero::wallet::Utf8String(copy.filename());
        from.push_back(copy);
        to.push_back(dir / dinero::wallet::Utf8Path(new_db + file.substr(old_db.size())));
    }
    // A leftover file under the new name would be taken over by this wallet,
    // and so would copies an earlier wallet of that name left behind.
    for (const auto& target : to) {
        if (present(target)) {
            throw std::runtime_error("A file named " + dinero::wallet::Utf8String(target.filename()) +
                                     " is already in the wallets folder; choose another name");
        }
    }
    for (const auto& stale : dinero::wallet::SetAsideCopiesOf(dir, cleanNewName)) {
        throw std::runtime_error("A file named " + dinero::wallet::Utf8String(stale.filename()) +
                                 " is already in the wallets folder; choose another name");
    }

    std::vector<size_t> moved;
    const auto undo_moves = [&]() {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            std::error_code ec;
            std::filesystem::rename(to[*it], from[*it], ec);
            if (ec) WLOG_ERR("[RENAME] Could not move " + dinero::wallet::Utf8String(to[*it]) + " back: " + ec.message());
        }
    };
    for (size_t i = 0; i < from.size(); ++i) {
        std::error_code ec;
        if (!std::filesystem::exists(from[i], ec)) continue;
        std::filesystem::rename(from[i], to[i], ec);
        if (ec) {
            undo_moves();
            throw std::runtime_error("Could not rename " + dinero::wallet::Utf8String(from[i].filename()) + ": " + ec.message());
        }
        moved.push_back(i);
    }

    // The notice names the copies by file name: name them under the new one.
    // Put back as it was if the registry then refuses the rename.
    std::optional<std::string> notice_before;
    try {
        notice_before = RenameSetAsideNotice(to.front(), old_db, new_db);
    } catch (const std::exception& e) {
        undo_moves();
        throw std::runtime_error(std::string("Could not rename the wallet's set-aside notice: ") + e.what());
    }

    // Same row, so its id (and a wallet selection pointing at it) is kept.
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "UPDATE wallets SET name = ?1, path = ?2 WHERE name = ?3";
    bool updated = sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr) == SQLITE_OK;
    if (updated) {
        const std::string new_path = dinero::wallet::Utf8String(to.front());
        sqlite3_bind_text(stmt, 1, cleanNewName.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, new_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, oldName.c_str(), -1, SQLITE_TRANSIENT);
        updated = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(registry_db_) == 1;
    }
    const std::string sql_error = sqlite3_errmsg(registry_db_);
    if (stmt) sqlite3_finalize(stmt);
    if (!updated) {
        if (notice_before) {
            try {
                WriteSetAsideNoticeText(to.front(), *notice_before);
            } catch (const std::exception& e) {
                WLOG_ERR("[RENAME] Could not put the set-aside notice back: " + std::string(e.what()));
            }
        }
        undo_moves();
        throw std::runtime_error("Failed to rename wallet in the registry: " + sql_error);
    }

    g_logger.info("Renamed wallet: " + oldName + " -> " + cleanNewName);
}

void WalletManager::remove(const std::string& name) {
    if (!exists(name)) {
        throw std::runtime_error("Wallet not found: " + name);
    }

    if (current_ == name) {
        throw std::runtime_error("Cannot delete currently active wallet");
    }

    if (!registry_db_) {
        throw std::runtime_error("Wallet registry not available");
    }

    // Resolve wallet DB file from registry.
    std::string wallet_path = getWalletPathFromRegistry(name);
    if (wallet_path.empty()) {
        throw std::runtime_error("Wallet path not found in registry: " + name);
    }

    // Safety check: don't delete wallets with unspent UTXOs. A missing
    // database is not created, and one that exists but cannot be read counts
    // as holding coins. The connection is query-only rather than read-only:
    // a read-only connection to a WAL database leaves its -wal and -shm files
    // behind when it closes.
    {
        std::error_code ec;
        if (std::filesystem::exists(dinero::wallet::Utf8Path(wallet_path), ec) || ec) {
            sqlite3* wallet_db = nullptr;
            bool readable = sqlite3_open_v2(wallet_path.c_str(), &wallet_db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
                            sqlite3_exec(wallet_db, "PRAGMA query_only = ON", nullptr, nullptr, nullptr) == SQLITE_OK;
            long long utxo_count = 0;
            if (readable) {
                sqlite3_stmt* q = nullptr;
                const char* has_table = "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='utxos'";
                readable = sqlite3_prepare_v2(wallet_db, has_table, -1, &q, nullptr) == SQLITE_OK &&
                           sqlite3_step(q) == SQLITE_ROW;
                const bool table = readable && sqlite3_column_int(q, 0) > 0;
                if (q) sqlite3_finalize(q);
                q = nullptr;
                if (readable && table) {
                    const char* utxo_sql = "SELECT COUNT(*) FROM utxos WHERE is_spent = 0";
                    readable = sqlite3_prepare_v2(wallet_db, utxo_sql, -1, &q, nullptr) == SQLITE_OK &&
                               sqlite3_step(q) == SQLITE_ROW;
                    if (readable) utxo_count = sqlite3_column_int64(q, 0);
                    if (q) sqlite3_finalize(q);
                }
            }
            if (wallet_db) sqlite3_close(wallet_db);
            if (!readable) {
                throw std::runtime_error("Cannot delete wallet: its wallet database could not be read");
            }
            if (utxo_count > 0) {
                throw std::runtime_error("Cannot delete wallet with unspent UTXOs (" + std::to_string(utxo_count) + ")");
            }
        }
    }

    // Shielded notes live in their own store. Notes of the legacy key scheme
    // carry keys the sender chose, which the recovery phrase cannot rebuild,
    // so a wallet with an unspent note is not deleted. A store that exists
    // but cannot be read counts as holding one.
    {
        const std::filesystem::path notes = dataDir_ / "wallets" / dinero::wallet::Utf8Path("shielded_notes_" + name + ".sqlite");
        std::error_code ec;
        if (std::filesystem::exists(notes, ec) || ec) {
            sqlite3* notes_db = nullptr;
            bool readable = sqlite3_open_v2(dinero::wallet::Utf8String(notes).c_str(), &notes_db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK;
            long long unspent = 0;
            if (readable) {
                sqlite3_stmt* q = nullptr;
                const char* has_table = "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='shielded_notes'";
                readable = sqlite3_prepare_v2(notes_db, has_table, -1, &q, nullptr) == SQLITE_OK &&
                           sqlite3_step(q) == SQLITE_ROW;
                const bool table = readable && sqlite3_column_int(q, 0) > 0;
                if (q) sqlite3_finalize(q);
                q = nullptr;
                if (readable && table) {
                    const char* count_sql = "SELECT COUNT(*) FROM shielded_notes WHERE spent = 0 AND value_una > 0";
                    readable = sqlite3_prepare_v2(notes_db, count_sql, -1, &q, nullptr) == SQLITE_OK &&
                               sqlite3_step(q) == SQLITE_ROW;
                    if (readable) unspent = sqlite3_column_int64(q, 0);
                    if (q) sqlite3_finalize(q);
                }
            }
            if (notes_db) sqlite3_close(notes_db);
            if (!readable) {
                throw std::runtime_error("Cannot delete wallet: its shielded note store could not be read");
            }
            if (unspent > 0) {
                throw std::runtime_error("Cannot delete wallet with unspent shielded notes (" +
                                         std::to_string(unspent) + ")");
            }
        }
    }

    // The registry row is deleted first, then the wallet's post-quantum key
    // and shielded note stores are moved to wallets/leftover/ (kept, not
    // destroyed, so a later wallet under this name never picks them up). In
    // this order no failure or crash leaves a registered wallet whose stores
    // are gone: before the commit nothing has moved; after it, a move that
    // fails (or never happens) leaves a deleted wallet's stores under its
    // name, which create() moves aside before reusing the name.
    const auto registry_error = [&](const std::string& what) {
        return std::runtime_error(what + ": " + std::string(sqlite3_errmsg(registry_db_)));
    };
    if (sqlite3_exec(registry_db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw registry_error("Failed to delete wallet from registry");
    }
    struct Rollback {
        sqlite3* db;
        bool active = true;
        ~Rollback() { if (active) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
    } rollback{registry_db_};
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(registry_db_, "DELETE FROM wallets WHERE name = ?", -1, &stmt, nullptr) != SQLITE_OK) {
            throw registry_error("Failed to prepare wallet deletion");
        }
        sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_STATIC);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) throw registry_error("Failed to delete wallet from registry");
    }
    if (sqlite3_exec(registry_db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw registry_error("Failed to delete wallet from registry");
    }
    rollback.active = false;

    try {
        dinero::wallet::MoveWalletStoresAside(dataDir_ / "wallets", name);  // all or nothing
    } catch (const std::exception& e) {
        WLOG_WARN("Deleted wallet '" + name + "' from the registry, but its stores could not be moved to "
                  "wallets/leftover/ and stay in wallets/: " + std::string(e.what()));
    }

    // Delete wallet files from disk.
    for (const std::string& file : {wallet_path, wallet_path + "-wal", wallet_path + "-shm"}) {
        std::error_code ec;
        std::filesystem::remove(dinero::wallet::Utf8Path(file), ec);
        if (ec) {
            WLOG_WARN("Deleted wallet from registry but failed to remove " + file + " (" + ec.message() + ")");
        }
    }

    g_logger.info("Deleted wallet: " + name);
}

// Validate Dinero bech32 address format
bool WalletManager::isValidDineroBech32(const std::string& addr) const {
    // Accept mainnet (din1), testnet (tdin1), and regtest (rdin1) addresses
    bool validPrefix = (addr.rfind("din1", 0) == 0) ||
                      (addr.rfind("tdin1", 0) == 0) ||
                      (addr.rfind("rdin1", 0) == 0);
    return validPrefix && addr.size() >= 20 && addr.size() <= 90;
}

namespace {
// #939 phase 2: the native v3 address pool. Deliberately NOT one of the
// OrdinaryGuards tables (utxos, transactions, watch_scripts, addresses, tip,
// sync_meta): issuing a pooled script and labelling it write only here, so the
// v3 receipts that bind the wallet's exact script domain stay valid. Every
// pooled script is an ordinary issued row (addresses + watch_scripts) from the
// moment it is pooled. Generation 0 is sealed by the enrollment coverage; each
// extension adds the next generation and returns the wallet to native Pending
// in the same transaction, so a row of the newest generation is covered by a
// sealed receipt exactly when the wallet is native Complete again.
constexpr const char* kNativePoolSchema =
    "CREATE TABLE IF NOT EXISTS native_v3_address_pool("
    "script_pubkey TEXT PRIMARY KEY NOT NULL CHECK(typeof(script_pubkey)='text' AND length(script_pubkey)=68),"
    "address TEXT NOT NULL UNIQUE,"
    "chain INTEGER NOT NULL CHECK(chain IN (0,1)),"
    "idx INTEGER NOT NULL CHECK(idx>=0),"
    "generation INTEGER NOT NULL CHECK(generation>=0),"
    "issued INTEGER NOT NULL DEFAULT 0 CHECK(issued IN (0,1) AND (chain=0 OR issued=0)),"
    "label TEXT NOT NULL DEFAULT '',"
    "issued_at INTEGER,"
    "UNIQUE(chain,idx))";
// v8.2.4 (#939): the P2MR receive pool of a native v3 wallet, also unguarded.
// Each row is an authenticated V7P2MRStore key at m/88'/1448'/0'/0/idx (leaf
// 0). AdoptP2MRIssuanceIntent inserts the row in the SAME wallet transaction
// that adopts its watch script, so every pooled script belongs to exactly one
// generation's domain. Generations share one sequence with the Taproot pool.
constexpr const char* kNativeP2MRPoolSchema =
    "CREATE TABLE IF NOT EXISTS native_v3_p2mr_pool("
    "script_pubkey TEXT PRIMARY KEY NOT NULL CHECK(typeof(script_pubkey)='text' AND "
    "length(script_pubkey)=68 AND substr(script_pubkey,1,4)='5320'),"
    "address TEXT NOT NULL UNIQUE,"
    "idx INTEGER NOT NULL UNIQUE CHECK(idx>=0),"
    "generation INTEGER NOT NULL CHECK(generation>=0),"
    "issued INTEGER NOT NULL DEFAULT 0 CHECK(issued IN (0,1)),"
    "label TEXT NOT NULL DEFAULT '',"
    "issued_at INTEGER)";
// An open P2MR fill a Pending wallet owes before its coverage may run:
// indices [first_idx, first_idx+count) of `generation`. Deleted by the
// adoption that pools its last index.
constexpr const char* kNativeP2MRTargetSchema =
    "CREATE TABLE IF NOT EXISTS native_v3_p2mr_target("
    "generation INTEGER PRIMARY KEY CHECK(generation>=0),"
    "first_idx INTEGER NOT NULL CHECK(first_idx>=0),"
    "count INTEGER NOT NULL CHECK(count>0))";
constexpr const char* kNativeP2MRPathPrefix = "m/88'/1448'/0'/0/";
struct PoolStatement {
    sqlite3* db;
    sqlite3_stmt* stmt=nullptr;
    PoolStatement(sqlite3* database,const char* sql):db(database) {
        if(sqlite3_prepare_v2(db,sql,-1,&stmt,nullptr)!=SQLITE_OK) {
            sqlite3_finalize(stmt);
            throw std::runtime_error("Native address pool SQL unavailable: "+std::string(sqlite3_errmsg(db)));
        }
    }
    ~PoolStatement(){sqlite3_finalize(stmt);}
    PoolStatement(const PoolStatement&)=delete;
    PoolStatement& operator=(const PoolStatement&)=delete;
    void Int(int i,int64_t value){if(sqlite3_bind_int64(stmt,i,value)!=SQLITE_OK)throw std::runtime_error("Native address pool bind failed");}
    void Text(int i,const std::string& value){
        if(value.size()>INT_MAX || sqlite3_bind_text(stmt,i,value.data(),int(value.size()),SQLITE_TRANSIENT)!=SQLITE_OK)
            throw std::runtime_error("Native address pool bind failed");
    }
    bool Row(){
        const int rc=sqlite3_step(stmt);
        if(rc==SQLITE_ROW)return true;
        if(rc!=SQLITE_DONE)throw std::runtime_error("Native address pool read failed: "+std::string(sqlite3_errmsg(db)));
        return false;
    }
    void Done(int expected_changes=-1){
        if(sqlite3_step(stmt)!=SQLITE_DONE ||
           (expected_changes>=0 && sqlite3_changes(db)!=expected_changes))
            throw std::runtime_error("Native address pool write failed: "+std::string(sqlite3_errmsg(db)));
    }
    std::string ColumnText(int c) const {
        const auto* p=reinterpret_cast<const char*>(sqlite3_column_text(stmt,c));
        if(sqlite3_column_type(stmt,c)!=SQLITE_TEXT || !p)throw std::runtime_error("Native address pool text malformed");
        return std::string(p,sqlite3_column_bytes(stmt,c));
    }
    int64_t ColumnInt(int c) const {
        if(sqlite3_column_type(stmt,c)!=SQLITE_INTEGER)throw std::runtime_error("Native address pool integer malformed");
        return sqlite3_column_int64(stmt,c);
    }
};
bool NativePoolPresent(sqlite3* db) {
    PoolStatement q(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name='native_v3_address_pool'");
    return q.Row();
}
int64_t NativePoolCount(sqlite3* db,const char* sql) {
    PoolStatement q(db,sql);
    if(!q.Row())throw std::runtime_error("Native address pool count unavailable");
    return q.ColumnInt(0);
}
// The pooled scripts of a chain up to and including the last one that has a
// coin, spent ones included. A restored wallet finds coins on scripts that it
// never handed out itself: the ones below may have been handed out as well.
int64_t NativeTaprootUsed(sqlite3* db,int chain) {
    PoolStatement q(db,"SELECT COALESCE(MAX(p.idx)+1,0) FROM native_v3_address_pool p WHERE p.chain=? "
        "AND EXISTS (SELECT 1 FROM utxos u WHERE u.address=p.address)");
    q.Int(1,chain);
    if(!q.Row())throw std::runtime_error("Native address pool use unavailable");
    return q.ColumnInt(0);
}
// Receive scripts that can still be handed out, and change scripts no coin has
// used yet (the same "unused" rule the native send applies when it picks change).
int64_t NativePoolUnissuedReceive(sqlite3* db) {
    PoolStatement q(db,"SELECT count(*) FROM native_v3_address_pool WHERE chain=0 AND issued=0 AND idx>=?");
    q.Int(1,NativeTaprootUsed(db,0));
    if(!q.Row())throw std::runtime_error("Native address pool count unavailable");
    return q.ColumnInt(0);
}
int64_t NativePoolUnusedChange(sqlite3* db) {
    return NativePoolCount(db,"SELECT count(*) FROM native_v3_address_pool p WHERE p.chain=1 "
        "AND NOT EXISTS (SELECT 1 FROM utxos u WHERE u.address=p.address)");
}
// Records every account-0 Taproot row of both chains that is not pooled yet.
// Receive rows below `issued_below` were (or may have been) shown to the user
// before they were pooled, so they count as issued and keep their label.
void NativePoolAdopt(sqlite3* db,int64_t generation,int64_t issued_below) {
    PoolStatement rows(db,"SELECT script_pubkey,address,change,idx,COALESCE(label,'') FROM addresses "
        "WHERE account=0 AND change IN (0,1) AND type='p2tr' AND script_pubkey IS NOT NULL "
        "AND lower(script_pubkey) NOT IN (SELECT script_pubkey FROM native_v3_address_pool) ORDER BY change,idx");
    std::vector<std::tuple<std::string,std::string,int64_t,int64_t,std::string>> found;
    while(rows.Row())found.emplace_back(rows.ColumnText(0),rows.ColumnText(1),rows.ColumnInt(2),rows.ColumnInt(3),rows.ColumnText(4));
    for(auto& [script,address,chain,idx,label]:found) {
        std::transform(script.begin(),script.end(),script.begin(),[](unsigned char c){return char(std::tolower(c));});
        const bool issued=chain==0 && idx<issued_below;
        PoolStatement insert(db,"INSERT INTO native_v3_address_pool(script_pubkey,address,chain,idx,generation,issued,label) "
            "VALUES(?,?,?,?,?,?,?)");
        insert.Text(1,script);insert.Text(2,address);insert.Int(3,chain);insert.Int(4,idx);
        insert.Int(5,generation);insert.Int(6,issued?1:0);insert.Text(7,issued?label:std::string());
        insert.Done(1);
    }
}
// The pooled row must still be the exact ordinary issued row (address,
// derivation index and watched script) it was recorded as.
void NativePoolRequireIssuedRow(sqlite3* db,const std::string& script_hex,const std::string& address,int chain,int64_t idx) {
    PoolStatement row(db,"SELECT 1 FROM addresses a JOIN watch_scripts w ON lower(hex(w.script_pubkey))=lower(a.script_pubkey) "
        "WHERE a.account=0 AND a.change=? AND a.idx=? AND a.address=? AND lower(a.script_pubkey)=? AND w.is_change=?");
    row.Int(1,chain);row.Int(2,idx);row.Text(3,address);row.Text(4,script_hex);row.Int(5,chain);
    if(!row.Row())throw std::runtime_error("Native address pool row lost its issued script");
}
// The sealed ordinary receipt is present. Its triggers null it on any write to
// the guarded script domain, so a present receipt proves the domain (and so
// every pooled row) is exactly the one its coverage replay sealed.
bool NativeOrdinaryReceiptSealed(sqlite3* db) {
    PoolStatement q(db,"SELECT count(*) FROM pragma_table_info('wallet_meta') "
        "WHERE name IN ('runtime_ordinary_receipt','runtime_ordinary_invalid')");
    if(!q.Row() || q.ColumnInt(0)!=2)return false;
    PoolStatement receipt(db,"SELECT runtime_ordinary_receipt IS NOT NULL AND runtime_ordinary_invalid=0 FROM wallet_meta WHERE id=1");
    return receipt.Row() && receipt.ColumnInt(0)==1;
}
bool NativeTablePresent(sqlite3* db,const char* name) {
    PoolStatement q(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
    q.Text(1,name);return q.Row();
}
// A wallet restored from its words does not know how many addresses it had
// used. It has found all its coins once `gap` scripts in a row after the last
// used one are unused; until then its pool grows. Each time, the replay reads
// the whole chain again: so the pool then covers twice the used part, and at
// least `gap` scripts more than are needed now.
bool NativeWalletRestored(sqlite3* db) {
    if(!NativeTablePresent(db,"settings"))return false;
    PoolStatement q(db,"SELECT value FROM settings WHERE key=?");
    q.Text(1,wallet::kRestoreRecoverySetting);
    return q.Row() && wallet::DecodeRestoreRecovery(q.ColumnText(0)).has_value();
}
struct NativeRestoreWindow {
    int64_t rows=0;  // Pooled scripts, from index 0.
    int64_t used=0;  // Up to and including the last used one.
    int64_t gap=0;
    bool Open() const { return rows<used+gap; }
    int64_t Target() const { return used+gap+std::max(gap,used); }
};
NativeRestoreWindow NativeTaprootWindow(sqlite3* db,int chain) {
    PoolStatement rows(db,"SELECT COALESCE(MAX(idx)+1,0) FROM native_v3_address_pool WHERE chain=?");
    rows.Int(1,chain);
    if(!rows.Row())throw std::runtime_error("Native address pool size unavailable");
    return {rows.ColumnInt(0),NativeTaprootUsed(db,chain),wallet::kRestoreTaprootGap};
}
// As NativeTaprootUsed. A P2MR coin (5320…) is known by its script only.
int64_t NativeP2MRUsed(sqlite3* db) {
    return NativePoolCount(db,"SELECT COALESCE(MAX(idx)+1,0) FROM native_v3_p2mr_pool "
        "WHERE script_pubkey IN (SELECT lower(script_pubkey) FROM utxos WHERE script_pubkey LIKE '5320%')");
}
NativeRestoreWindow NativeP2MRWindow(sqlite3* db) {
    return {NativePoolCount(db,"SELECT COALESCE(MAX(idx)+1,0) FROM native_v3_p2mr_pool"),
            NativeP2MRUsed(db),wallet::kRestoreP2mrGap};
}
// Newest generation across both pool tables (one shared sequence).
int64_t NativePoolNewestGeneration(sqlite3* db) {
    int64_t newest=0;
    if(NativePoolPresent(db))
        newest=NativePoolCount(db,"SELECT COALESCE(MAX(generation),0) FROM native_v3_address_pool");
    if(NativeTablePresent(db,"native_v3_p2mr_pool"))
        newest=std::max(newest,NativePoolCount(db,"SELECT COALESCE(MAX(generation),0) FROM native_v3_p2mr_pool"));
    return newest;
}
// Pool index of an exact m/88'/1448'/0'/0/idx leaf-0 path, else nullopt.
std::optional<int64_t> NativeP2MRPoolIndex(const std::string& path,uint32_t leaf) {
    const std::string prefix(kNativeP2MRPathPrefix);
    if(leaf!=0 || !path.starts_with(prefix))return std::nullopt;
    const auto digits=path.substr(prefix.size());
    if(digits.empty() || digits.size()>9 || (digits.size()>1 && digits[0]=='0') ||
       !std::all_of(digits.begin(),digits.end(),[](char c){return c>='0' && c<='9';}))
        return std::nullopt;
    return std::stoll(digits);
}
// The open target that owes `idx` and has no pool row for it yet.
std::optional<int64_t> NativeP2MRTargetOwing(sqlite3* db,int64_t idx) {
    if(!NativeTablePresent(db,"native_v3_p2mr_target"))return std::nullopt;
    if(NativeTablePresent(db,"native_v3_p2mr_pool")) {
        PoolStatement pooled(db,"SELECT 1 FROM native_v3_p2mr_pool WHERE idx=?");
        pooled.Int(1,idx);
        if(pooled.Row())return std::nullopt;
    }
    PoolStatement q(db,"SELECT generation FROM native_v3_p2mr_target WHERE ?>=first_idx AND ?<first_idx+count");
    q.Int(1,idx);q.Int(2,idx);
    if(!q.Row())return std::nullopt;
    return q.ColumnInt(0);
}
std::vector<int64_t> NativeP2MRMissing(sqlite3* db) {
    std::vector<int64_t> missing;
    if(!NativeTablePresent(db,"native_v3_p2mr_target"))return missing;
    std::vector<std::pair<int64_t,int64_t>> targets;
    { PoolStatement q(db,"SELECT first_idx,count FROM native_v3_p2mr_target ORDER BY first_idx");
      while(q.Row())targets.emplace_back(q.ColumnInt(0),q.ColumnInt(1)); }
    const bool pool=NativeTablePresent(db,"native_v3_p2mr_pool");
    for(const auto& [first,count]:targets)
        for(int64_t idx=first;idx<first+count;++idx) {
            bool present=false;
            if(pool){PoolStatement q(db,"SELECT 1 FROM native_v3_p2mr_pool WHERE idx=?");q.Int(1,idx);present=q.Row();}
            if(!present)missing.push_back(idx);
        }
    return missing;
}
int64_t NativeP2MRUnissued(sqlite3* db) {
    if(!NativeTablePresent(db,"native_v3_p2mr_pool"))return 0;
    PoolStatement q(db,"SELECT count(*) FROM native_v3_p2mr_pool WHERE issued=0 AND idx>=?");
    q.Int(1,NativeP2MRUsed(db));
    if(!q.Row())throw std::runtime_error("Native P2MR pool count unavailable");
    return q.ColumnInt(0);
}
// Pools an adopted owed index in the caller's wallet transaction, and closes
// its target once every index of that target is pooled.
void NativeP2MRPoolAdopted(sqlite3* db,const std::string& path,uint32_t leaf,
                           const std::string& address,const std::vector<uint8_t>& script) {
    const auto idx=NativeP2MRPoolIndex(path,leaf);
    if(!idx)return;
    const auto generation=NativeP2MRTargetOwing(db,*idx);
    if(!generation)return;
    if(script.size()!=34 || script[0]!=0x53 || script[1]!=0x20 || address.empty())
        throw std::runtime_error("Native P2MR pool adoption script malformed");
    static constexpr char digits[]="0123456789abcdef";
    std::string hex;hex.reserve(68);
    for(const auto byte:script){hex+=digits[byte>>4];hex+=digits[byte&15];}
    if(sqlite3_exec(db,kNativeP2MRPoolSchema,nullptr,nullptr,nullptr)!=SQLITE_OK)
        throw std::runtime_error("Native P2MR pool schema unavailable");
    { PoolStatement insert(db,"INSERT INTO native_v3_p2mr_pool(script_pubkey,address,idx,generation,issued,label) "
          "VALUES(?,?,?,?,0,'')");
      insert.Text(1,hex);insert.Text(2,address);insert.Int(3,*idx);insert.Int(4,*generation);insert.Done(1); }
    PoolStatement close(db,"DELETE FROM native_v3_p2mr_target WHERE generation=? AND "
        "(SELECT count(*) FROM native_v3_p2mr_pool p WHERE p.idx>=first_idx AND p.idx<first_idx+count)=count");
    close.Int(1,*generation);close.Done();
}
// P2MR pool scripts can be derived only with the loaded PQ master and a key
// store path. A wallet without them keeps a Taproot-only pool (P2MR is never
// "low" for it, so its extensions cannot loop on P2MR).
bool NativeP2MRDerivable(const WalletManager& wallet) {
    auto key = wallet.GetV7PqMasterKey();
    const bool ok = key.has_value() && !wallet.GetV7P2MRStorePath().empty();
    if (key) OPENSSL_cleanse(key->data(), key->size());
    return ok;
}
bool NativeP2MRLow(sqlite3* db) {
    if (NativeTablePresent(db, "native_v3_p2mr_target") &&
        NativePoolCount(db, "SELECT count(*) FROM native_v3_p2mr_target") != 0) return false;
    return !NativeTablePresent(db, "native_v3_p2mr_pool") ||
        NativeP2MRUnissued(db) < WalletManager::kNativeV3PoolLowWater ||
        (NativeWalletRestored(db) && NativeP2MRWindow(db).Open());
}
// In the caller's enrollment/extension transaction: records the P2MR fill of
// `generation`. The first time, every authenticated P2MR key already issued
// at m/88'/1448'/0'/0/idx (leaf 0) with its watch script (the creation-time
// address, anything shown) is pooled as issued, generation 0.
void NativeP2MROpenTarget(sqlite3* db, int64_t generation, const std::string& store_path,
                          int64_t wallet_id) {
    if (sqlite3_exec(db, kNativeP2MRPoolSchema, nullptr, nullptr, nullptr) != SQLITE_OK ||
        sqlite3_exec(db, kNativeP2MRTargetSchema, nullptr, nullptr, nullptr) != SQLITE_OK)
        throw std::runtime_error("Native P2MR pool schema unavailable");
    std::vector<wallet::P2MRStoredAddress> stored;
    if (!store_path.empty() && std::filesystem::exists(wallet::Utf8Path(store_path))) {
        wallet::V7P2MRStore store;
        if (store.OpenExistingReadOnly(store_path) != wallet::V7P2MRStore::OpenResult::Ok)
            throw std::runtime_error("Native P2MR pool key store unavailable");
        stored = store.ListByWallet(wallet_id);
    }
    int64_t next = 0;
    if (NativePoolCount(db, "SELECT count(*) FROM native_v3_p2mr_pool") != 0)
        next = NativePoolCount(db, "SELECT MAX(idx)+1 FROM native_v3_p2mr_pool");
    const bool adopt = next == 0;
    for (const auto& row : stored) {
        const auto idx = NativeP2MRPoolIndex(row.derivation_path, row.leaf_index);
        if (!idx) continue;
        next = std::max(next, *idx + 1);
        if (!adopt) continue;
        const auto script = wallet::BuildP2MRScriptPubKey(row.merkle_root);
        PoolStatement watched(db, "SELECT 1 FROM watch_scripts WHERE script_pubkey=?");
        if (sqlite3_bind_blob(watched.stmt, 1, script.data(), int(script.size()), SQLITE_TRANSIENT) != SQLITE_OK)
            throw std::runtime_error("Native P2MR pool bind failed");
        if (!watched.Row()) continue;  // an interrupted issuance: repaired, never pooled here
        static constexpr char digits[] = "0123456789abcdef";
        std::string hex;
        for (const auto byte : script) { hex += digits[byte >> 4]; hex += digits[byte & 15]; }
        PoolStatement insert(db, "INSERT INTO native_v3_p2mr_pool(script_pubkey,address,idx,generation,issued,label) "
            "VALUES(?,?,?,0,1,?)");
        insert.Text(1, hex); insert.Text(2, row.address); insert.Int(3, *idx); insert.Text(4, row.label);
        insert.Done(1);
    }
    PoolStatement target(db, "INSERT INTO native_v3_p2mr_target(generation,first_idx,count) VALUES(?,?,?)");
    int64_t count = WalletManager::kNativeV3ReceivePool;
    if (NativeWalletRestored(db)) count = std::max(count, NativeP2MRWindow(db).Target() - next);
    target.Int(1, generation); target.Int(2, next); target.Int(3, count);
    target.Done(1);
}
} // namespace

void WalletManager::setAddressLabel(const std::string& addr, const std::string& label, bool is_system) {
    if (current_wallet_id_ == -1) {
        throw std::runtime_error("No wallet is currently open");
    }
    {
        // #939: a label is an UPDATE of the guarded addresses table. After
        // native v3 enrollment it would invalidate the wallet's receipts.
        // Phase 2: an issued pool address keeps its label in the unguarded
        // pool row instead.
        auto lease = AcquireDatabaseLease();
        if (lease->NativeV3TransparentState() != NativeV3State::Absent) {
            auto* db = lease->Database();
            if (db && sqlite3_get_autocommit(db) && NativePoolPresent(db)) {
                std::optional<std::string> existing;
                {
                    PoolStatement row(db, "SELECT label FROM native_v3_address_pool WHERE address=? AND chain=0 AND issued=1");
                    row.Text(1, addr);
                    if (row.Row()) existing = row.ColumnText(0);
                }
                if (existing) {
                    const bool keep = is_system && !existing->empty();
                    if (!keep) {
                        PoolStatement update(db, "UPDATE native_v3_address_pool SET label=? WHERE address=? AND chain=0 AND issued=1");
                        update.Text(1, label);
                        update.Text(2, addr);
                        update.Done(1);
                    }
                    return;
                }
            }
            throw std::runtime_error("Address labels for this wallet are not available on this node yet (wallet index v3)");
        }
    }

    // Validate address format
    if (!isValidDineroBech32(addr)) {
        throw std::runtime_error("Invalid address format (must be din1..., tdin1..., or rdin1...)");
    }

    sqlite3_stmt* stmt;

    // First try to update existing HD address
    // Only update if: setting user label OR address has no label yet OR it's a system label being overwritten by system
    const char* update_hd_sql = is_system
        ? "UPDATE addresses SET label = ? WHERE address = ? AND wallet_id = ? AND (label IS NULL OR label = '' OR is_system_label = 1)"
        : "UPDATE addresses SET label = ?, is_system_label = 0 WHERE address = ? AND wallet_id = ?";
    int rc = sqlite3_prepare_v2(db_, update_hd_sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        throw std::runtime_error("Failed to prepare HD label update: " + std::string(sqlite3_errmsg(db_)));
    }

    sqlite3_bind_text(stmt, 1, label.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, addr.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 3, current_wallet_id_);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        throw std::runtime_error("Failed to set HD address label: " + std::string(sqlite3_errmsg(db_)));
    }

    // If system label was set successfully, also set the is_system_label flag
    if (is_system && sqlite3_changes(db_) > 0) {
        const char* set_system_sql = "UPDATE addresses SET is_system_label = 1 WHERE address = ? AND wallet_id = ?";
        rc = sqlite3_prepare_v2(db_, set_system_sql, -1, &stmt, nullptr);
        if (rc == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, addr.c_str(), -1, SQLITE_STATIC);
            sqlite3_bind_int(stmt, 2, current_wallet_id_);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    // If no HD address was updated, upsert into address book
    if (sqlite3_changes(db_) == 0) {
        const char* upsert_sql = R"(
            INSERT INTO wallet_addresses(wallet_id, address, label)
            VALUES(?, ?, ?)
            ON CONFLICT(wallet_id, address) DO UPDATE SET label=excluded.label
        )";

        rc = sqlite3_prepare_v2(db_, upsert_sql, -1, &stmt, nullptr);
        if (rc != SQLITE_OK) {
            throw std::runtime_error("Failed to prepare address book upsert: " + std::string(sqlite3_errmsg(db_)));
        }

        sqlite3_bind_int(stmt, 1, current_wallet_id_);
        sqlite3_bind_text(stmt, 2, addr.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, label.c_str(), -1, SQLITE_STATIC);

        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        if (rc != SQLITE_DONE) {
            throw std::runtime_error("Failed to upsert address book entry: " + std::string(sqlite3_errmsg(db_)));
        }
    }
}

void WalletManager::addHDAddress(const std::string& addr, int account, int change, int index, const std::string& label) {
    if (!db_) {
        throw std::runtime_error("No wallet database is currently open");
    }

    // Validate address format
    if (!isValidDineroBech32(addr)) {
        throw std::runtime_error("Invalid address format (must be din1..., tdin1..., or rdin1...)");
    }

    sqlite3_stmt* stmt;
    const bool addresses_has_wallet_id = columnExists(db_, "addresses", "wallet_id");
    const char* sql = addresses_has_wallet_id
        ? R"(
            INSERT OR REPLACE INTO addresses(wallet_id, account, change, idx, address, label, type)
            VALUES(?, ?, ?, ?, ?, ?, 'p2wpkh')
        )"
        : R"(
            INSERT OR REPLACE INTO addresses(account, change, idx, address, label, type)
            VALUES(?, ?, ?, ?, ?, 'p2wpkh')
        )";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        throw std::runtime_error("Failed to prepare HD address insert: " + std::string(sqlite3_errmsg(db_)));
    }

    int bind_index = 1;
    if (addresses_has_wallet_id) {
        sqlite3_bind_int(stmt, bind_index++, 1);
    }
    sqlite3_bind_int(stmt, bind_index++, account);
    sqlite3_bind_int(stmt, bind_index++, change);
    sqlite3_bind_int(stmt, bind_index++, index);
    sqlite3_bind_text(stmt, bind_index++, addr.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, bind_index++, label.c_str(), -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        throw std::runtime_error("Failed to insert HD address: " + std::string(sqlite3_errmsg(db_)));
    }
}

namespace {
// The existing issuance paths own the wallet lifecycle mutex. These SQL
// owners keep the issued address, key path and watched script indivisible.
void IssuanceCheck(sqlite3* db,int actual,int expected) {
    if(actual!=expected)throw std::runtime_error("Address issuance SQL failure: "+std::string(sqlite3_errmsg(db)));
}
struct IssuedStatement {
    sqlite3* db;
    std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)> value{nullptr,sqlite3_finalize};
    IssuedStatement(sqlite3* database,const char* sql):db(database) {
        sqlite3_stmt* raw=nullptr;const int rc=sqlite3_prepare_v2(db,sql,-1,&raw,nullptr);value.reset(raw);
        IssuanceCheck(db,rc,SQLITE_OK);
    }
    void Int(int i,int64_t n){IssuanceCheck(db,sqlite3_bind_int64(value.get(),i,n),SQLITE_OK);}
    void Text(int i,const std::string& text){
        if(text.size()>INT_MAX)throw std::runtime_error("Address issuance text too large");
        IssuanceCheck(db,sqlite3_bind_text(value.get(),i,text.data(),int(text.size()),SQLITE_TRANSIENT),SQLITE_OK);
    }
    void Blob(int i,const void* bytes,int n){IssuanceCheck(db,sqlite3_bind_blob(value.get(),i,bytes,n,SQLITE_TRANSIENT),SQLITE_OK);}
    void Key(int i,const std::optional<wallet::KeyID>& key) {
        if(key)Blob(i,key->data(),int(key->size()));
        else IssuanceCheck(db,sqlite3_bind_null(value.get(),i),SQLITE_OK);
    }
    void Done(bool inserted=false){
        IssuanceCheck(db,sqlite3_step(value.get()),SQLITE_DONE);
        if(inserted && sqlite3_changes(db)!=1)throw std::runtime_error("Address issuance row not inserted");
    }
};
class IssuedAddressTransaction {
    sqlite3* db_;bool owned_=false;
    void Exec(const char* sql){IssuanceCheck(db_,sqlite3_exec(db_,sql,nullptr,nullptr,nullptr),SQLITE_OK);}
public:
    explicit IssuedAddressTransaction(sqlite3* db):db_(db) {
        if(!db_ || !sqlite3_get_autocommit(db_))throw std::runtime_error("Address issuance requires its own transaction");
        Exec("PRAGMA synchronous=FULL");
        { IssuedStatement policy(db_,"PRAGMA synchronous");
          IssuanceCheck(db_,sqlite3_step(policy.value.get()),SQLITE_ROW);
          if(sqlite3_column_int(policy.value.get(),0)!=2)throw std::runtime_error("Address issuance durability unavailable");
          policy.Done(); }
        Exec("BEGIN IMMEDIATE");owned_=true;
    }
    ~IssuedAddressTransaction(){
        if(owned_ && !sqlite3_get_autocommit(db_) &&
           sqlite3_exec(db_,"ROLLBACK",nullptr,nullptr,nullptr)!=SQLITE_OK && !sqlite3_get_autocommit(db_))std::terminate();
    }
    void Commit(){Exec("COMMIT");owned_=false;}
    IssuedAddressTransaction(const IssuedAddressTransaction&)=delete;
    IssuedAddressTransaction& operator=(const IssuedAddressTransaction&)=delete;
};

// A separate P2MR key-store commit can precede its wallet watch-script
// commit. Only an exact durable intent permits adoption of that key row. The
// caller has already authenticated its ciphertext, public key and address.
bool AdoptP2MRIssuanceIntent(sqlite3* db,const wallet::P2MRStoredAddress& row,
                             const std::vector<uint8_t>& script) {
    if(!db || sqlite3_get_autocommit(db))
        throw std::runtime_error("P2MR issuance recovery requires a wallet transaction");
    IssuedStatement schema(db,"SELECT 1 FROM sqlite_schema WHERE type='table' AND name='p2mr_issuance_intent_v1'");
    const int present=sqlite3_step(schema.value.get());
    if(present==SQLITE_DONE)return false;
    IssuanceCheck(db,present,SQLITE_ROW);schema.Done();
    IssuedStatement intent(db,"SELECT path,leaf_index FROM p2mr_issuance_intent_v1 WHERE id=1");
    const int found=sqlite3_step(intent.value.get());
    if(found==SQLITE_DONE)return false;
    IssuanceCheck(db,found,SQLITE_ROW);
    if(sqlite3_column_type(intent.value.get(),0)!=SQLITE_TEXT ||
       sqlite3_column_type(intent.value.get(),1)!=SQLITE_INTEGER)
        throw std::runtime_error("P2MR issuance intent malformed");
    const auto* bytes=static_cast<const char*>(sqlite3_column_blob(intent.value.get(),0));
    const int size=sqlite3_column_bytes(intent.value.get(),0);
    const int64_t leaf=sqlite3_column_int64(intent.value.get(),1);
    if(!bytes||size<=0||size>128||std::memchr(bytes,0,size)||leaf<0||leaf>UINT32_MAX)
        throw std::runtime_error("P2MR issuance intent malformed");
    const std::string expected(bytes,size);
    intent.Done();
    if(expected!=row.derivation_path || uint32_t(leaf)!=row.leaf_index)return false;
    IssuedStatement policy(db,"PRAGMA synchronous");
    IssuanceCheck(db,sqlite3_step(policy.value.get()),SQLITE_ROW);
    if(sqlite3_column_type(policy.value.get(),0)!=SQLITE_INTEGER ||
       sqlite3_column_int64(policy.value.get(),0)!=2)
        throw std::runtime_error("P2MR issuance repair requires FULL durability");
    policy.Done();
    IssuedStatement watched(db,"SELECT path,is_change FROM watch_scripts WHERE script_pubkey=?");
    watched.Blob(1,script.data(),int(script.size()));
    const int watch=sqlite3_step(watched.value.get());
    if(watch==SQLITE_DONE) {
        watched.value.reset();
        IssuedStatement add(db,"INSERT INTO watch_scripts(script_pubkey,path,is_change,last_seen_height,created_at) "
            "VALUES(?,?,0,0,strftime('%s','now'))");
        add.Blob(1,script.data(),int(script.size()));add.Text(2,expected);add.Done(true);
    } else {
        IssuanceCheck(db,watch,SQLITE_ROW);
        const auto* path=static_cast<const char*>(sqlite3_column_blob(watched.value.get(),0));
        const int n=sqlite3_column_bytes(watched.value.get(),0);
        if(sqlite3_column_type(watched.value.get(),0)!=SQLITE_TEXT || !path ||
           n!=size || std::memcmp(path,expected.data(),size)!=0 ||
           sqlite3_column_type(watched.value.get(),1)!=SQLITE_INTEGER ||
           sqlite3_column_int64(watched.value.get(),1)!=0)
            throw std::runtime_error("P2MR issuance watch owner conflicts");
        watched.Done();
    }
    IssuedStatement clear(db,"DELETE FROM p2mr_issuance_intent_v1 WHERE id=1 AND path=? AND leaf_index=?");
    clear.Text(1,expected);clear.Int(2,leaf);clear.Done(true);
    // v8.2.4: an index an open native v3 P2MR target owes is pooled here,
    // atomically with its watch script, so its generation's domain is exact.
    NativeP2MRPoolAdopted(db,expected,uint32_t(leaf),row.address,script);
    return true;
}
// The key store is a file of its own: a wallet file put back from an older
// copy does not know the keys made since. The caller has opened this one with
// the wallet's own master and checked its address, so it is watched again.
void WatchStoredP2MRKey(sqlite3* db,const wallet::P2MRStoredAddress& row,const std::vector<uint8_t>& script) {
    {
        IssuedStatement watched(db,"SELECT 1 FROM watch_scripts WHERE script_pubkey=?");
        watched.Blob(1,script.data(),int(script.size()));
        const int found=sqlite3_step(watched.value.get());
        if(found!=SQLITE_DONE){IssuanceCheck(db,found,SQLITE_ROW);return;}
    }
    IssuedStatement add(db,"INSERT INTO watch_scripts(script_pubkey,path,is_change,last_seen_height,created_at) "
        "VALUES(?,?,0,0,strftime('%s','now'))");
    add.Blob(1,script.data(),int(script.size()));add.Text(2,row.derivation_path);add.Done(true);
}
bool IssuanceWalletColumn(sqlite3* db,const char* table) {
    const std::string sql="PRAGMA table_info("+std::string(table)+")";
    IssuedStatement query(db,sql.c_str());bool found=false;int rc;size_t rows=0;
    while((rc=sqlite3_step(query.value.get()))==SQLITE_ROW) {
        const auto* name=sqlite3_column_text(query.value.get(),1);
        if(!name)throw std::runtime_error("Address issuance schema unavailable");
        found|=std::string_view(reinterpret_cast<const char*>(name))=="wallet_id";++rows;
    }
    IssuanceCheck(db,rc,SQLITE_DONE);
    if(!rows)throw std::runtime_error("Address issuance table unavailable");
    return found;
}
void PersistIssuedAddress(sqlite3* db,int change,int index,const std::string& address,
        const std::string& label,const std::string& type,const std::string& script_hex,
        const std::vector<uint8_t>& script,const std::string& path,
        const std::optional<wallet::KeyID>& key,const std::optional<wallet::KeyID>& internal,
        const std::optional<wallet::KeyID>& output) {
    const auto now=std::time(nullptr);
    const bool wallet_column=IssuanceWalletColumn(db,"addresses");
    IssuedStatement row(db,wallet_column?
        "INSERT INTO addresses(wallet_id,account,change,idx,address,label,type,script_pubkey,key_id,internal_key_id,output_key_id,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)":
        "INSERT INTO addresses(account,change,idx,address,label,type,script_pubkey,key_id,internal_key_id,output_key_id,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)");
    int n=1;if(wallet_column)row.Int(n++,1);
    row.Int(n++,0);row.Int(n++,change);row.Int(n++,index);row.Text(n++,address);row.Text(n++,label);
    row.Text(n++,type);row.Text(n++,script_hex);row.Key(n++,key);row.Key(n++,internal);row.Key(n++,output);row.Int(n++,now);row.Done(true);
    const bool path_wallet=IssuanceWalletColumn(db,"address_derivation_paths");
    IssuedStatement derived(db,path_wallet?
        "INSERT INTO address_derivation_paths(address,wallet_id,derivation_path,script_pubkey,account,change,address_index,created_at) VALUES(?,?,?,?,?,?,?,?)":
        "INSERT INTO address_derivation_paths(address,derivation_path,script_pubkey,account,change,address_index,created_at) VALUES(?,?,?,?,?,?,?)");
    n=1;derived.Text(n++,address);if(path_wallet)derived.Int(n++,1);
    derived.Text(n++,path);derived.Text(n++,script_hex);derived.Int(n++,0);derived.Int(n++,change);derived.Int(n++,index);derived.Int(n++,now);derived.Done(true);
    IssuedStatement watched(db,"INSERT OR IGNORE INTO watch_scripts(script_pubkey,path,is_change,last_seen_height,created_at) VALUES(?,?,?,0,?)");
    watched.Blob(1,script.data(),int(script.size()));watched.Text(2,path);watched.Int(3,change);watched.Int(4,now);watched.Done();
    // An existing watch row may be reused only with the exact issuance path.
    IssuedStatement check(db,"SELECT path,is_change FROM watch_scripts WHERE script_pubkey=?");check.Blob(1,script.data(),int(script.size()));
    IssuanceCheck(db,sqlite3_step(check.value.get()),SQLITE_ROW);
    const auto* stored=sqlite3_column_text(check.value.get(),0);
    if(sqlite3_column_type(check.value.get(),0)!=SQLITE_TEXT || !stored ||
       std::string(reinterpret_cast<const char*>(stored),sqlite3_column_bytes(check.value.get(),0))!=path ||
       sqlite3_column_type(check.value.get(),1)!=SQLITE_INTEGER || sqlite3_column_int64(check.value.get(),1)!=change)
        throw std::runtime_error("Address issuance watch ownership mismatch");
    check.Done();
}
// The exact BIP86 derivation that Taproot issuance persists. Shared with the
// native v3 receive pool so a pooled row is byte-identical to an issued one.
struct DerivedTaprootRow {
    std::string address,script_hex,path;
    std::vector<uint8_t> script;
    std::optional<wallet::KeyID> key,internal,output;
};
DerivedTaprootRow DeriveBip86Row(const std::vector<uint8_t>& seed,int change,int index,ILogger* logger) {
    if(seed.empty()||change<0||change>1||index<0)throw std::runtime_error("Taproot derivation input invalid");
    auto master_key=dinero::crypto::HDKeychain::fromSeed(seed);
    auto purpose_key=master_key.derive(86|0x80000000);
    auto coin_key=purpose_key.derive(dinero::consensus::DINERO_COIN_TYPE|0x80000000);
    auto account_key=coin_key.derive(0|0x80000000);
    auto chain_key=account_key.derive(static_cast<uint32_t>(change));
    auto derived_key=chain_key.derive(static_cast<uint32_t>(index));
    const auto pubkey=derived_key.getPublicKey();
    if(pubkey.size()!=33)throw std::runtime_error("Taproot derived pubkey is not 33 bytes");
    std::vector<uint8_t> xonly(pubkey.begin()+1,pubkey.end());
    std::array<uint8_t,32> output_key{};
    if(!ComputeTaprootOutputKey(xonly,output_key,logger))throw std::runtime_error("Taproot output key unavailable");
    std::string hrp=dinero::HrpForActiveNetworkRef();
    if(hrp.empty())hrp="din";
    DerivedTaprootRow row;
    row.address=bech32::Encode(hrp,1,std::vector<uint8_t>(output_key.begin(),output_key.end()),bech32::Encoding::BECH32M);
    if(row.address.empty())throw std::runtime_error("Taproot address encoding failed");
    row.script={0x51,0x20};row.script.insert(row.script.end(),output_key.begin(),output_key.end());
    row.script_hex="5120"+bytesToHex(output_key.data(),output_key.size());
    std::array<uint8_t,32> internal{};std::copy(xonly.begin(),xonly.end(),internal.begin());
    row.internal=wallet::ComputeKeyIDFromXOnly(internal);
    row.output=wallet::ComputeKeyIDFromXOnly(output_key);
    row.key=row.internal;
    row.path="m/86'/"+std::to_string(dinero::consensus::DINERO_COIN_TYPE)+"'/0'/"+
        std::to_string(change)+"/"+std::to_string(index);
    return row;
}
} // namespace
// What AuthenticateHdInventory found for all addresses. In the same transaction
// it answers for each of them, without reading all of them again each time.
struct WalletManager::CheckedHdAddresses {
    std::map<std::vector<uint8_t>,std::array<uint32_t,5>> paths;
    bool imported=false;  // There are address rows of imports (account -1).
};
namespace {
// Validate explicit BIP84/BIP86 ownership claims without repairing records or
// publishing derived secrets. The caller owns the wallet transaction and seed.
std::optional<std::array<uint32_t,5>> AuthenticateHdInventory(
    sqlite3* db,const std::vector<uint8_t>& seed,const std::vector<uint8_t>* requested_script=nullptr,
    std::map<std::vector<uint8_t>,std::array<uint32_t,5>>* paths=nullptr) {
    const auto text=[](sqlite3_stmt* q,int col) {
        if(sqlite3_column_type(q,col)!=SQLITE_TEXT)throw std::runtime_error("HD inventory text type invalid");
        const auto* p=static_cast<const char*>(sqlite3_column_blob(q,col));
        const int n=sqlite3_column_bytes(q,col);
        if(!p || n<=0 || std::memchr(p,0,n))throw std::runtime_error("HD inventory text invalid");
        return std::string(p,n);
    };
    const auto integer=[](sqlite3_stmt* q,int col) {
        if(sqlite3_column_type(q,col)!=SQLITE_INTEGER)throw std::runtime_error("HD inventory integer type invalid");
        return sqlite3_column_int64(q,col);
    };
    const auto parse=[](const std::string& path) {
        std::array<uint32_t,5> parts{};size_t pos=2;
        if(path.compare(0,2,"m/")!=0)throw std::runtime_error("HD inventory path invalid");
        for(size_t i=0;i<parts.size();++i) {
            const auto start=pos;uint64_t value=0;
            while(pos<path.size() && path[pos]>='0' && path[pos]<='9') {
                value=value*10+uint32_t(path[pos++]-'0');
                if(value>0x7fffffff)throw std::runtime_error("HD inventory path range invalid");
            }
            if(pos==start)throw std::runtime_error("HD inventory path component missing");
            parts[i]=uint32_t(value);
            if(i<3 && (pos==path.size() || path[pos++]!='\''))throw std::runtime_error("HD inventory hardened path invalid");
            if(i<4 && (pos==path.size() || path[pos++]!='/'))throw std::runtime_error("HD inventory path separator invalid");
        }
        if(pos!=path.size() || (parts[0]!=84 && parts[0]!=86) || parts[3]>1)
            throw std::runtime_error("HD inventory path policy unsupported");
        return parts;
    };
    const auto script_text=[&](sqlite3_stmt* q,int col) {
        std::vector<uint8_t> bytes;
        if(!util::unhex(text(q,col),bytes) || bytes.empty())throw std::runtime_error("HD inventory script invalid");
        return bytes;
    };
    const bool address_wallet=IssuanceWalletColumn(db,"addresses");
    const bool path_wallet=IssuanceWalletColumn(db,"address_derivation_paths");
    const std::string sql=R"(SELECT p.address,p.derivation_path,p.script_pubkey,p.account,p.change,p.address_index,
        a.address,a.script_pubkey,a.account,a.change,a.idx,a.type,a.key_id,a.internal_key_id,a.output_key_id,)"+
        std::string(address_wallet?"a.wallet_id":"1")+","+std::string(path_wallet?"p.wallet_id":"1")+R"( FROM address_derivation_paths p
        LEFT JOIN addresses a ON a.address=p.address)"+
        std::string(requested_script?" WHERE lower(p.script_pubkey)=? OR lower(a.script_pubkey)=?":"")+" ORDER BY p.address";
    std::map<std::vector<uint8_t>,std::string> authenticated;
    IssuedStatement inventory(db,sql.c_str());int rc;
    std::optional<std::array<uint32_t,5>> requested_path;
    if(requested_script) {
        inventory.Text(1,util::hex(*requested_script));inventory.Text(2,util::hex(*requested_script));
    }
    while((rc=sqlite3_step(inventory.value.get()))==SQLITE_ROW) {
        auto* q=inventory.value.get();const auto address=text(q,0),path=text(q,1);const auto parts=parse(path);
        const auto recorded=script_text(q,2);
        if(text(q,6)!=address || script_text(q,7)!=recorded || integer(q,15)!=1 || integer(q,16)!=1 ||
           integer(q,3)!=parts[2] || integer(q,4)!=parts[3] || integer(q,5)!=parts[4] ||
           integer(q,8)!=parts[2] || integer(q,9)!=parts[3] || integer(q,10)!=parts[4])
            throw std::runtime_error("HD inventory address/path metadata mismatch");
        BIP32Deriver derive(seed.data(),seed.size());
        for(size_t i=0;i<3;++i)derive.deriveHardened(parts[i]);
        derive.deriveNormal(parts[3]);derive.deriveNormal(parts[4]);
        std::vector<uint8_t> program,script;
        wallet::KeyID primary{};std::optional<wallet::KeyID> internal_id,output_id;
        if(parts[0]==86) {
            const auto internal=derive.getXOnlyPubkey();std::array<uint8_t,32> output{};
            if(!TaprootKeys::ComputeTweakedPubkey(internal,output))throw std::runtime_error("HD inventory public derivation failed");
            program.assign(output.begin(),output.end());script={0x51,0x20};
            primary=wallet::ComputeKeyIDFromXOnly(internal);internal_id=primary;output_id=wallet::ComputeKeyIDFromXOnly(output);
        } else {
            const auto pub=derive.getCompressedPubkey();primary=wallet::ComputeKeyID(std::vector<uint8_t>(pub.begin(),pub.end()));
            program.assign(primary.begin(),primary.end());script={0x00,0x14};
        }
        script.insert(script.end(),program.begin(),program.end());
        bool address_matches=false;
        // Preserve recorded historical network encodings; this is ownership
        // authentication, not authorization to spend on a different network.
        for(const char* hrp:{"din","tdin","rdin"})
            address_matches|=address==bech32::Encode(hrp,parts[0]==86?1:0,program,
                parts[0]==86?bech32::Encoding::BECH32M:bech32::Encoding::BECH32);
        if(!address_matches || script!=recorded || text(q,11)!=(parts[0]==86?"p2tr":"p2wpkh"))
            throw std::runtime_error("HD inventory seed/address/script mismatch");
        const auto key_matches=[&](int col,const std::optional<wallet::KeyID>& expected) {
            // Older issuance predates KeyID columns. Authenticate every present
            // value, but do not invent or backfill an absent identifier.
            if(sqlite3_column_type(q,col)==SQLITE_NULL)return true;
            return expected && sqlite3_column_type(q,col)==SQLITE_BLOB && sqlite3_column_bytes(q,col)==20 &&
                sqlite3_column_blob(q,col) && CRYPTO_memcmp(sqlite3_column_blob(q,col),expected->data(),20)==0;
        };
        if(!key_matches(12,primary) || !key_matches(13,internal_id) || !key_matches(14,output_id))
            throw std::runtime_error("HD inventory key identifier mismatch");
        IssuedStatement watch(db,"SELECT path,is_change FROM watch_scripts WHERE script_pubkey=?");
        watch.Blob(1,script.data(),int(script.size()));IssuanceCheck(db,sqlite3_step(watch.value.get()),SQLITE_ROW);
        if(text(watch.value.get(),0)!=path || integer(watch.value.get(),1)!=parts[3])
            throw std::runtime_error("HD inventory watch binding mismatch");
        watch.Done();
        const auto [owner,inserted]=authenticated.emplace(script,path);
        if(!inserted && owner->second!=path)throw std::runtime_error("HD inventory conflicting script owner");
        if(paths)paths->insert_or_assign(script,parts);
        if(requested_script) {
            if(script!=*requested_script || (requested_path && *requested_path!=parts))
                throw std::runtime_error("HD signing script owner mismatch");
            requested_path=parts;
        }
    }
    IssuanceCheck(db,rc,SQLITE_DONE);
    // Reverse-check explicit HD watch claims so deleting their path/address
    // companion cannot silently downgrade them to watch-only recognition.
    const std::string watch_sql=std::string("SELECT script_pubkey,path FROM watch_scripts")+
        (requested_script?" WHERE script_pubkey=?":"")+" ORDER BY script_pubkey";
    IssuedStatement watched(db,watch_sql.c_str());
    if(requested_script)watched.Blob(1,requested_script->data(),int(requested_script->size()));
    while((rc=sqlite3_step(watched.value.get()))==SQLITE_ROW) {
        auto* q=watched.value.get();const auto path=text(q,1);
        if(path.compare(0,4,"m/84")!=0 && path.compare(0,4,"m/86")!=0)continue;
        parse(path);
        if(sqlite3_column_type(q,0)!=SQLITE_BLOB || sqlite3_column_bytes(q,0)<=0 || !sqlite3_column_blob(q,0))
            throw std::runtime_error("HD inventory watch script invalid");
        const auto* p=static_cast<const uint8_t*>(sqlite3_column_blob(q,0));
        const std::vector<uint8_t> script(p,p+sqlite3_column_bytes(q,0));
        const auto found=authenticated.find(script);
        if(found==authenticated.end() || found->second!=path)throw std::runtime_error("HD inventory orphan watch claim");
    }
    IssuanceCheck(db,rc,SQLITE_DONE);
    return requested_path;
}
} // namespace

std::optional<uint32_t> WalletManager::PathIndex(const std::string& path, const std::string& chain) {
    if (!path.starts_with(chain)) return std::nullopt;
    uint32_t index = 0;
    const char* const end = path.data() + path.size();
    const auto [last, error] = std::from_chars(path.data() + chain.size(), end, index);
    if (error != std::errc{} || last != end || index >= 65536) return std::nullopt;
    return index;
}

std::map<std::string, uint64_t> WalletManager::AmountByScript() const {
    std::lock_guard<std::recursive_mutex> ownership(database_lifecycle_mutex_);
    if (!db_) throw std::runtime_error("No wallet is currently open");
    IssuedStatement coins(db_, "SELECT lower(script_pubkey),SUM(CASE WHEN is_spent=0 THEN amount ELSE 0 END) FROM utxos GROUP BY 1");
    std::map<std::string, uint64_t> found;
    int rc;
    while ((rc = sqlite3_step(coins.value.get())) == SQLITE_ROW)
        if (const auto* script = sqlite3_column_text(coins.value.get(), 0))
            found[reinterpret_cast<const char*>(script)] = uint64_t(sqlite3_column_int64(coins.value.get(), 1));
    IssuanceCheck(db_, rc, SQLITE_DONE);
    return found;
}

void WalletManager::EraseOwnScripts(std::map<std::string, uint64_t>& coins) {
    for (const auto& script : AcquireDatabaseLease()->PublicScriptHexes()) coins.erase(script);
    const auto quantum = [&] {
        return std::any_of(coins.begin(), coins.end(), [](const auto& coin) { return coin.first.starts_with("5320"); });
    };
    // As many as the recovery of this wallet looks for.
    NativeRestoreWindow window{0, 0, wallet::kRestoreP2mrGap};
    for (int64_t index = 0; quantum(); ++index) {
        if (index == window.rows) {
            if (!window.Open()) return;
            window.rows = window.Target();
        }
        auto key = DeriveV7Bip32Material(0, 0, uint32_t(index));
        if (!key) return;
        const auto pair = wallet::pq::DerivePQKeypair(key->private_key, key->chain_code, 0);
        OPENSSL_cleanse(key->private_key.data(), key->private_key.size());
        OPENSSL_cleanse(key->chain_code.data(), key->chain_code.size());
        if (coins.erase(util::hex(wallet::BuildP2MRScriptPubKey(
                wallet::pq::ComputeSingleLeafMerkleRoot(consensus::pq::SCHEME_ID_ML_DSA_65, pair.pubkey())))) != 0)
            window.used = index + 1;
    }
}

size_t WalletManager::ReissueTaprootAddresses(const std::map<std::vector<uint8_t>, std::string>& known) {
    std::lock_guard<std::recursive_mutex> ownership(database_lifecycle_mutex_);
    if (wallet_locked_ || master_seed_.empty()) return 0;
    size_t issued = 0;
    for (int change : {0, 1}) {
        const std::string chain = "m/86'/" + std::to_string(dinero::consensus::DINERO_COIN_TYPE) + "'/0'/" +
            std::to_string(change) + "/";
        int last = -1;
        for (const auto& [script, path] : known)
            if (const auto index = PathIndex(path, chain);
                index && DeriveBip86Row(master_seed_, change, int(*index), logger_).script == script)
                last = std::max(last, int(*index));
        // The gap of a rescan: some of them may have been given out without a coin so far.
        for (int index = getNextAddressIndex(0, change); last >= 0 && index <= last + 20; ++index, ++issued)
            if ((change ? getNewChangeAddress("", "taproot") : getNewAddress("", "taproot")).empty())
                throw std::runtime_error("Known address unavailable");
    }
    return issued;
}

int WalletManager::getNextAddressIndex(int account, int change) const {
    std::lock_guard<std::recursive_mutex> ownership(database_lifecycle_mutex_);
    if(!db_ || current_wallet_id_==-1)throw std::runtime_error("No wallet is currently open");
    IssuedStatement query(db_,"SELECT COALESCE(MAX(idx),-1)+1 FROM addresses WHERE account=? AND change=?");
    query.Int(1,account);query.Int(2,change);IssuanceCheck(db_,sqlite3_step(query.value.get()),SQLITE_ROW);
    const auto next=sqlite3_column_int64(query.value.get(),0);
    if(sqlite3_column_type(query.value.get(),0)!=SQLITE_INTEGER || next<0 || next>INT_MAX)
        throw std::runtime_error("Address derivation index exhausted or invalid");
    query.Done();return int(next);
}

bool WalletManager::isAddressMine(const std::string& addr) const {
    if (current_wallet_id_ == -1) {
        WLOG_WARN("❌ isAddressMine: current_wallet_id_ is -1 (not set)");
        return false;
    }

    if (!db_) {
        WLOG_WARN("❌ isAddressMine: db_ is null");
        return false;
    }

    sqlite3_stmt* stmt;
    const char* sql = "SELECT 1 FROM addresses WHERE wallet_id = ? AND address = ? LIMIT 1";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        WLOG_WARN("❌ isAddressMine: SQL prepare failed: " + std::string(sqlite3_errmsg(db_)));
        return false;
    }

    sqlite3_bind_int(stmt, 1, current_wallet_id_);
    sqlite3_bind_text(stmt, 2, addr.c_str(), -1, SQLITE_STATIC);

    WLOG_DEBUG("🔍 isAddressMine: Checking wallet_id=" + std::to_string(current_wallet_id_) + " for address=" + addr);

    bool is_mine = false;
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        is_mine = true;
        WLOG_DEBUG("✅ isAddressMine: Address found in wallet");
    } else if (rc != SQLITE_DONE) {
        WLOG_WARN("❌ isAddressMine: Query failed: " + std::string(sqlite3_errmsg(db_)));
    }

    sqlite3_finalize(stmt);

    if (is_mine) {
        return true;
    }

    const std::string p2mr_store_path = GetV7P2MRStorePath();
    if (!p2mr_store_path.empty()) {
        wallet::V7P2MRStore p2mr_store;
        if (p2mr_store.Open(p2mr_store_path) == wallet::V7P2MRStore::OpenResult::Ok &&
            p2mr_store.GetByAddress(current_wallet_id_, addr).has_value()) {
            WLOG_DEBUG("✅ isAddressMine: Address found in v7 P2MR store");
            return true;
        }
    }

    WLOG_DEBUG("❌ isAddressMine: Address NOT found in legacy or v7 stores");
    return false;
}

std::set<std::string> WalletManager::DatabaseLease::PublicScriptHexes() const {
    // Same two sources as isScriptMine, with checked reads. A failed read
    // must not be presented as an empty wallet.
    PoolStatement rows(db_, "SELECT lower(script_pubkey) FROM addresses WHERE length(script_pubkey)>0 "
                            "UNION ALL SELECT lower(hex(script_pubkey)) FROM watch_scripts WHERE length(script_pubkey)>0");
    std::set<std::string> scripts;
    while (rows.Row()) scripts.emplace(rows.ColumnText(0));
    return scripts;
}

bool WalletManager::isScriptMine(const std::string& script_pubkey) const {
    if (current_wallet_id_ == -1 || !db_) {
        return false;
    }

    // 1) Primary ownership source: addresses table (scriptPubKey text).
    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "SELECT 1 FROM addresses WHERE script_pubkey = ? LIMIT 1";
        int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
        if (rc != SQLITE_OK) {
            return false;
        }
        sqlite3_bind_text(stmt, 1, script_pubkey.c_str(), -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc == SQLITE_ROW) {
            return true;
        }
    }

    // 2) Fallback ownership source: watch_scripts table (scriptPubKey BLOB).
    // This is critical for iOS NodeCore watch registration, which can track scripts
    // that are not yet present in the addresses table.
    if (script_pubkey.empty() || (script_pubkey.size() % 2) != 0) {
        return false;
    }

    std::vector<uint8_t> script_bytes;
    script_bytes.reserve(script_pubkey.size() / 2);
    for (size_t i = 0; i < script_pubkey.size(); i += 2) {
        unsigned int byte = 0;
        if (std::sscanf(script_pubkey.c_str() + i, "%2x", &byte) != 1) {
            return false;
        }
        script_bytes.push_back(static_cast<uint8_t>(byte));
    }

    sqlite3_stmt* watch_stmt = nullptr;
    const char* watch_sql = "SELECT 1 FROM watch_scripts WHERE script_pubkey = ? LIMIT 1";
    int watch_rc = sqlite3_prepare_v2(db_, watch_sql, -1, &watch_stmt, nullptr);
    if (watch_rc != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_blob(watch_stmt, 1, script_bytes.data(), static_cast<int>(script_bytes.size()), SQLITE_STATIC);
    watch_rc = sqlite3_step(watch_stmt);
    sqlite3_finalize(watch_stmt);

    return watch_rc == SQLITE_ROW;
}

std::optional<std::string> WalletManager::getAddressLabel(const std::string& addr) const {
    if (current_wallet_id_ == -1) {
        return std::nullopt;
    }
    // #939 phase 2: a native v3 pool row owns its label (unguarded table).
    try {
        if (db_ && NativePoolPresent(db_)) {
            PoolStatement row(db_, "SELECT label FROM native_v3_address_pool WHERE address=?");
            row.Text(1, addr);
            if (row.Row()) return row.ColumnText(0);
        }
    } catch (const std::exception&) {
        return std::nullopt;
    }

    sqlite3_stmt* stmt;
    const char* sql = "SELECT label FROM addresses WHERE address = ? AND wallet_id = ?";
    
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return std::nullopt;
    }
    
    sqlite3_bind_text(stmt, 1, addr.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, current_wallet_id_);
    
    std::optional<std::string> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* label = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (label) {
            result = std::string(label);
        }
    }
    
    sqlite3_finalize(stmt);
    return result;
}

bool WalletManager::isSystemLabel(const std::string& addr) const {
    if (current_wallet_id_ == -1) {
        return false;
    }

    sqlite3_stmt* stmt;
    const char* sql = "SELECT is_system_label FROM addresses WHERE address = ? AND wallet_id = ?";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(stmt, 1, addr.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, current_wallet_id_);

    bool is_system = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        is_system = sqlite3_column_int(stmt, 0) == 1;
    }

    sqlite3_finalize(stmt);
    return is_system;
}

std::vector<AddressRow> WalletManager::listAddresses(bool includeLabels) const {
    std::vector<AddressRow> addresses;
    
    if (current_wallet_id_ == -1) {
        return addresses;
    }
    
    sqlite3_stmt* stmt;
    
    // Per-wallet database: addresses table has no wallet_id column
    // Simplified query - just get addresses from addresses table
    const char* sql = R"(
        SELECT address,
               COALESCE(label,'') AS label,
               account, change, idx, 0 AS external,
               COALESCE(type,'p2wpkh') AS type,
               COALESCE(script_pubkey,'') AS script_pubkey
          FROM addresses
         ORDER BY change, account, idx, address
    )";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return addresses;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        // SEATBELT: Validate address before use
        const char* addr_cstr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (!addr_cstr || strlen(addr_cstr) == 0) {
            logCorruptRow("addresses", "address", "NULL or empty address");
            continue;  // Skip this row, continue with others
        }

        AddressRow row;
        row.address = addr_cstr;

        if (includeLabels) {
            const char* label = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            if (label) {
                row.label = std::string(label);
            }
        }

        row.account = sqlite3_column_int(stmt, 2);
        row.change = sqlite3_column_int(stmt, 3);
        row.index = sqlite3_column_int(stmt, 4);
        row.external = sqlite3_column_int(stmt, 5) != 0;

        // Get address type (p2wpkh or p2tr)
        const char* type_str = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        if (type_str) {
            row.type = std::string(type_str);
        }

        // Get scriptPubKey (Bitcoin-grade: use scriptPubKey for ownership, not address strings)
        const char* script_pubkey = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 7));
        if (script_pubkey) {
            row.script_pubkey = std::string(script_pubkey);
        }

        addresses.push_back(std::move(row));
    }

    sqlite3_finalize(stmt);
    // #939 phase 2: a native v3 pool row owns its label (unguarded table).
    if (includeLabels) {
        try {
            if (NativePoolPresent(db_)) {
                std::map<std::string, std::string> labels;
                PoolStatement pool(db_, "SELECT address,label FROM native_v3_address_pool");
                while (pool.Row()) labels[pool.ColumnText(0)] = pool.ColumnText(1);
                for (auto& row : addresses) {
                    const auto found = labels.find(row.address);
                    if (found != labels.end()) row.label = found->second;
                }
            }
        } catch (const std::exception&) {
            logCorruptRow("native_v3_address_pool", "label", "pool labels unavailable");
        }
    }
    return addresses;
}

std::set<std::string> WalletManager::nativePoolHiddenAddresses() const {
    std::set<std::string> hidden;
    if (current_wallet_id_ == -1 || !db_ || !NativePoolPresent(db_)) return hidden;
    PoolStatement rows(db_, "SELECT p.address FROM native_v3_address_pool p WHERE (p.chain=1 OR p.issued=0) "
        "AND NOT EXISTS (SELECT 1 FROM utxos u WHERE u.address=p.address)");
    while (rows.Row()) hidden.insert(rows.ColumnText(0));
    // P2MR keys live in a separate store, but their unissued v3 pool rows are
    // watched reserves just like the Taproot pool. Do not show all twenty as
    // addresses handed to the user. The RPC still displays a funded reserve.
    if (NativeTablePresent(db_, "native_v3_p2mr_pool")) {
        PoolStatement p2mr(db_, "SELECT address FROM native_v3_p2mr_pool WHERE issued=0");
        while (p2mr.Row()) hidden.insert(p2mr.ColumnText(0));
    }
    return hidden;
}

WalletManager::NativePoolIssue WalletManager::issueNativePoolAddress(const std::string& label) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    NativePoolIssue result;
    const auto refuse = [&](const char* message, const char* code, bool retryable) {
        result.address.clear();
        result.error = message;
        result.error_code = code;
        result.retryable = retryable;
        return result;
    };
    if (current_wallet_id_ < 0 || !db_ || !sqlite3_get_autocommit(db_))
        throw std::runtime_error("Native address pool owner unavailable");
    auto lease = AcquireDatabaseLease();
    if (lease->LegacyTransparentState() != LegacyTransparentState::Absent)
        throw std::runtime_error("Native address pool requires a native v3 wallet");
    const auto state = lease->NativeV3TransparentState();
    if (state == NativeV3State::Absent)
        throw std::runtime_error("Native address pool requires a native v3 wallet");
    auto* db = lease->Database();
    checkUnlockTimeout();
    const bool locked = wallet_locked_;
    IssuedAddressTransaction transaction(db);
    const auto exhausted = [&] {
        return locked
            ? refuse(kNativeWalletAddressPoolUnlockRequired, "wallet_native_address_pool_unlock_required", false)
            : refuse(kNativeWalletAddressPoolExtending, "wallet_native_address_pool_extending", true);
    };
    // A wallet enrolled before the pool existed has every receive row on show
    // already; its first extension adopts them as issued.
    if (!NativePoolPresent(db)) {
        if (state == NativeV3State::Complete) return exhausted();
        return refuse(kNativeWalletAddressUnavailableOnV3, "wallet_native_address_unavailable_on_v3", false);
    }
    const auto newest = NativePoolNewestGeneration(db);
    // Issuable: covered by a SEALED receipt's replay.
    //  - Complete: the present ordinary receipt sealed the whole current
    //    domain (every generation). Any guarded write would have nulled it.
    //  - Pending with newest > 0: an extension is in flight. Every older
    //    generation was in the domain its predecessor receipt sealed (the
    //    extension requires that receipt); the newest is not covered yet.
    //  - Pending with newest == 0: first enrollment; nothing is sealed.
    int64_t below = 0;
    if (state == NativeV3State::Complete) {
        if (!NativeOrdinaryReceiptSealed(db))
            return refuse(kNativeWalletAddressUnavailableOnV3, "wallet_native_address_unavailable_on_v3", true);
        below = std::numeric_limits<int64_t>::max();
    } else if (newest > 0) {
        below = newest;
    } else {
        return refuse(kNativeWalletAddressUnavailableOnV3, "wallet_native_address_unavailable_on_v3", false);
    }
    std::string script, address;
    int64_t idx = 0;
    {
        PoolStatement next(db, "SELECT script_pubkey,address,idx FROM native_v3_address_pool "
            "WHERE chain=0 AND issued=0 AND generation<? AND idx>=? ORDER BY idx LIMIT 1");
        next.Int(1, below);
        next.Int(2, NativeTaprootUsed(db, 0));
        if (!next.Row()) return exhausted();
        script = next.ColumnText(0);
        address = next.ColumnText(1);
        idx = next.ColumnInt(2);
    }
    NativePoolRequireIssuedRow(db, script, address, 0, idx);
    PoolStatement issue(db, "UPDATE native_v3_address_pool SET issued=1,label=?,issued_at=? "
        "WHERE script_pubkey=? AND chain=0 AND issued=0");
    issue.Text(1, label);
    issue.Int(2, static_cast<int64_t>(std::time(nullptr)));
    issue.Text(3, script);
    issue.Done(1);
    // No guard fired: the sealed receipt is still exactly as it was.
    if (state == NativeV3State::Complete && !NativeOrdinaryReceiptSealed(db))
        throw std::runtime_error("Native address issuance touched the sealed script domain");
    transaction.Commit();
    result.address = std::move(address);
    return result;
}

WalletManager::NativePoolIssue WalletManager::issueNativeP2MRPoolAddress(const std::string& label) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    NativePoolIssue result;
    const auto refuse = [&](const char* message, const char* code, bool retryable) {
        result.address.clear();
        result.error = message;
        result.error_code = code;
        result.retryable = retryable;
        return result;
    };
    if (current_wallet_id_ < 0 || !db_ || !sqlite3_get_autocommit(db_))
        throw std::runtime_error("Native P2MR pool owner unavailable");
    // An unencrypted wallet restored by an older release gets its P2MR master
    // at its first P2MR request; the pool then extends (opening writes nothing).
    ensureRecoveredPqMaster();
    auto lease = AcquireDatabaseLease();
    if (lease->LegacyTransparentState() != LegacyTransparentState::Absent)
        throw std::runtime_error("Native P2MR pool requires a native v3 wallet");
    const auto state = lease->NativeV3TransparentState();
    if (state == NativeV3State::Absent)
        throw std::runtime_error("Native P2MR pool requires a native v3 wallet");
    auto* db = lease->Database();
    checkUnlockTimeout();
    const bool locked = wallet_locked_;
    const auto exhausted = [&] {
        // A wallet that can never derive P2MR keys (no PQ master or key
        // store) keeps the honest unavailable refusal; others extend.
        if (!locked && !NativeP2MRDerivable(*this))
            return refuse(kNativeWalletP2MRUnavailableOnV3, "wallet_native_p2mr_unavailable_on_v3", false);
        return locked
            ? refuse(kNativeWalletAddressPoolUnlockRequired, "wallet_native_address_pool_unlock_required", false)
            : refuse(kNativeWalletAddressPoolExtending, "wallet_native_address_pool_extending", true);
    };
    std::string script, address;
    int64_t idx = 0;
    {
        IssuedAddressTransaction transaction(db);
        if (!NativeTablePresent(db, "native_v3_p2mr_pool")) {
            if (state == NativeV3State::Complete) return exhausted();
            return refuse(kNativeWalletAddressUnavailableOnV3, "wallet_native_address_unavailable_on_v3", false);
        }
        const auto newest = NativePoolNewestGeneration(db);
        int64_t below = 0;
        if (state == NativeV3State::Complete) {
            if (!NativeOrdinaryReceiptSealed(db))
                return refuse(kNativeWalletAddressUnavailableOnV3, "wallet_native_address_unavailable_on_v3", true);
            below = std::numeric_limits<int64_t>::max();
        } else if (newest > 0) {
            below = newest;
        } else {
            return refuse(kNativeWalletAddressUnavailableOnV3, "wallet_native_address_unavailable_on_v3", false);
        }
        {
            PoolStatement next(db, "SELECT script_pubkey,address,idx FROM native_v3_p2mr_pool "
                "WHERE issued=0 AND generation<? AND idx>=? ORDER BY idx LIMIT 1");
            next.Int(1, below);
            next.Int(2, NativeP2MRUsed(db));
            if (!next.Row()) return exhausted();
            script = next.ColumnText(0);
            address = next.ColumnText(1);
            idx = next.ColumnInt(2);
        }
        // The pooled row must still be the exact watched P2MR script at its path.
        {
            PoolStatement watched(db, "SELECT 1 FROM watch_scripts WHERE lower(hex(script_pubkey))=? AND path=? AND is_change=0");
            watched.Text(1, script);
            watched.Text(2, std::string(kNativeP2MRPathPrefix) + std::to_string(idx));
            if (!watched.Row()) throw std::runtime_error("Native P2MR pool row lost its watched script");
        }
        PoolStatement issue(db, "UPDATE native_v3_p2mr_pool SET issued=1,label=?,issued_at=? "
            "WHERE script_pubkey=? AND issued=0");
        issue.Text(1, label);
        issue.Int(2, static_cast<int64_t>(std::time(nullptr)));
        issue.Text(3, script);
        issue.Done(1);
        if (state == NativeV3State::Complete && !NativeOrdinaryReceiptSealed(db))
            throw std::runtime_error("Native P2MR issuance touched the sealed script domain");
        transaction.Commit();
    }
    // The label also lives in the separate key store (not a guarded table).
    if (!label.empty()) {
        wallet::V7P2MRStore store;
        if (store.Open(GetV7P2MRStorePath()) == wallet::V7P2MRStore::OpenResult::Ok) {
            const auto row = store.GetByAddress(current_wallet_id_, address);
            if (!row || !store.UpdateLabelIfExact(current_wallet_id_, address, row->merkle_root, row->pubkey,
                    row->derivation_path, row->leaf_index, label))
                WLOG_WARN("Native P2MR pool label not recorded in the key store");
        }
    }
    result.address = std::move(address);
    return result;
}

void WalletManager::removeAddress(const std::string& addr) {
    if (current_wallet_id_ == -1) {
        throw std::runtime_error("No wallet is currently open");
    }
    
    sqlite3_stmt* stmt;
    const char* sql = "DELETE FROM wallet_addresses WHERE wallet_id = ? AND address = ?";
    
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        throw std::runtime_error("Failed to prepare address removal: " + std::string(sqlite3_errmsg(db_)));
    }
    
    sqlite3_bind_int(stmt, 1, current_wallet_id_);
    sqlite3_bind_text(stmt, 2, addr.c_str(), -1, SQLITE_STATIC);
    
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    
    if (rc != SQLITE_DONE) {
        throw std::runtime_error("Failed to remove address: " + std::string(sqlite3_errmsg(db_)));
    }
    
    // Note: We only remove from wallet_addresses (address book), not from addresses (HD addresses)
    // HD addresses should not be removable as they are part of the wallet's derivation
}

void WalletManager::close() {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (database_leases_ != 0) throw std::logic_error("Cannot close wallet during database delivery");
    AdvanceDatabaseSession();
    if (utxo_index_) {
        utxo_index_->ClearRegisteredAddresses();
    }

    // Scrub sensitive material whenever a wallet is closed/destroyed.
    clearPrivateKeyCache();
    secureClearBytes(master_seed_);
    secureClearString(encryption_key_);
    OPENSSL_cleanse(pq_master_key_.data(), pq_master_key_.size());
    pq_master_key_loaded_ = false;
    // Viewing authority may survive wallet.lock so background scanning can
    // continue, but it must never survive closing/switching wallets. Retaining
    // either cache here would let the next wallet opened in this process scan
    // with the previous wallet's incoming or outgoing identity.
    for (auto& ivk : shielded_incoming_viewing_keys_) {
        OPENSSL_cleanse(ivk.data(), ivk.size());
    }
    for (auto& authority : shielded_recipient_viewing_authorities_) {
        OPENSSL_cleanse(&authority, sizeof(authority));
    }
    for (auto& ovk : shielded_outgoing_viewing_keys_) {
        OPENSSL_cleanse(ovk.data(), ovk.size());
    }
    shielded_incoming_viewing_keys_.clear();
    shielded_recipient_viewing_authorities_.clear();
    shielded_outgoing_viewing_keys_.clear();
    primary_address_.clear();
    wallet_locked_ = true;
    unlock_timeout_ = 0;
    unlock_time_ = 0;

    // Stop Lightning for this wallet before closing database - DISABLED: Lightning is standalone
    // if (lightning_service_) {
    //     lightning_service_->StopForWallet();
    // }

    // HDWallet is injected by WalletService and remains owned there.
    hd_wallet_ = nullptr;

    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    current_.clear();
    current_wallet_id_ = -1;
}

void WalletManager::closeRegistry() {
    if (registry_db_) {
        sqlite3_close(registry_db_);
        registry_db_ = nullptr;
    }
}

// ═══════════════════════════════════════════════════════════════
// Wallet Registry Helper Methods
// ═══════════════════════════════════════════════════════════════

bool WalletManager::registerWalletInRegistry(
    const std::string& name,
    const std::string& path,
    const std::string& network,
    bool encrypted,
    const std::vector<uint8_t>& fingerprint
) {
    if (!registry_db_) {
        WLOG_ERR("Registry database not open");
        return false;
    }

    try {
        sqlite3_stmt* stmt = nullptr;
        // Metadata refreshes must not use INSERT OR REPLACE. SQLite implements
        // REPLACE as delete-then-insert, which changes the registry row id and
        // clears last_opened. That can make a different wallet active after a
        // clean restart even though this wallet was the last one opened.
        const char* sql = R"(
            INSERT INTO wallets (name, path, network, encrypted, fingerprint, created_at)
            VALUES (?, ?, ?, ?, ?, strftime('%s','now'))
            ON CONFLICT(name) DO UPDATE SET
                path = excluded.path,
                network = excluded.network,
                encrypted = excluded.encrypted,
                fingerprint = excluded.fingerprint
        )";

        if (sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            WLOG_ERR("Failed to prepare registry insert: " + std::string(sqlite3_errmsg(registry_db_)));
            return false;
        }

        sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, network.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 4, encrypted ? 1 : 0);

        if (!fingerprint.empty()) {
            sqlite3_bind_blob(stmt, 5, fingerprint.data(), fingerprint.size(), SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_null(stmt, 5);
        }

        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        if (rc != SQLITE_DONE) {
            WLOG_ERR("Failed to register wallet in registry: " + std::string(sqlite3_errmsg(registry_db_)));
            return false;
        }

        WLOG_INFO("✅ Registered wallet in registry: " + name);
        return true;

    } catch (const std::exception& e) {
        WLOG_ERR("Exception while registering wallet: " + std::string(e.what()));
        return false;
    }
}

std::string WalletManager::getWalletPathFromRegistry(const std::string& name) const {
    if (!registry_db_) {
        WLOG_ERR("Registry database not open");
        return "";
    }

    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT path FROM wallets WHERE name = ? LIMIT 1";

    if (sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        WLOG_ERR("Failed to prepare registry query");
        return "";
    }

    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_STATIC);

    std::string path;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* path_cstr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        // SEATBELT: Log and return empty if path is corrupt
        if (!path_cstr || strlen(path_cstr) == 0) {
            logCorruptRow("wallets", "path", ("NULL or empty path for wallet: " + name).c_str());
            // Return empty - caller will handle as "wallet not found"
        } else {
            path = path_cstr;
        }
    }

    sqlite3_finalize(stmt);
    return path;
}

void WalletManager::updateWalletPathInRegistry(const std::string& name, const std::string& newPath) {
    if (!registry_db_) return;

    sqlite3_stmt* stmt = nullptr;
    const char* sql = "UPDATE wallets SET path = ? WHERE name = ?";
    if (sqlite3_prepare_v2(registry_db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, newPath.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
}

void WalletManager::updateLastOpened(const std::string& name) {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (!registry_db_) throw std::runtime_error("Wallet registry unavailable");
    IssuedAddressTransaction transaction(registry_db_);
    IssuedStatement timestamp(registry_db_,
        "UPDATE wallets SET last_opened = strftime('%s','now') WHERE name = ?");
    timestamp.Text(1, name);
    timestamp.Done(true);
    IssuedStatement selected(registry_db_,
        "INSERT INTO wallet_selection(singleton,wallet_id) "
        "SELECT 1,id FROM wallets WHERE name=? "
        "ON CONFLICT(singleton) DO UPDATE SET wallet_id=excluded.wallet_id");
    selected.Text(1, name);
    selected.Done(true);
    transaction.Commit();
}

namespace {

// Length of the UTF-8 sequence that starts at in[i] if it is a well-formed
// character worth keeping in a wallet name, else 0. Refuses overlong forms,
// surrogates, code points above U+10FFFF, C1 controls, and the invisible
// characters that make two names look alike or reorder text (zero-width,
// direction marks and overrides, line/paragraph separators, BOM).
size_t KeptWalletNameCharLength(const std::string& in, size_t i) {
    const auto b = [&](size_t k) { return static_cast<unsigned char>(in[k]); };
    const unsigned char lead = b(i);
    size_t len = 0;
    uint32_t cp = 0;
    if (lead >= 0xC2 && lead <= 0xDF) { len = 2; cp = lead & 0x1F; }
    else if (lead >= 0xE0 && lead <= 0xEF) { len = 3; cp = lead & 0x0F; }
    else if (lead >= 0xF0 && lead <= 0xF4) { len = 4; cp = lead & 0x07; }
    else return 0;
    if (i + len > in.size()) return 0;
    for (size_t k = 1; k < len; ++k) {
        if ((b(i + k) & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (b(i + k) & 0x3F);
    }
    if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))) return 0;
    if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
    if (cp <= 0x9F || cp == 0xA0 || cp == 0xAD) return 0;
    if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0x2028 && cp <= 0x202E) ||
        (cp >= 0x2060 && cp <= 0x2069) || cp == 0xFEFF) return 0;
    return len;
}

// The wallet name as stored: the registry row name and the file stem
// wallets/wallet_<name>.db are always this. ASCII letters, digits, space,
// '_' and '-' are kept, and with keepLetters also every other well-formed
// UTF-8 character; spaces are trimmed and collapsed; the result is at most
// 64 bytes (cut at a character boundary) and never a Windows device name.
// keepLetters=false is the rule nodes used before, kept to recognise the
// rows that rule left behind.
std::string CleanWalletName(const std::string& in, bool keepLetters) {
    std::string s;
    s.reserve(in.size());

    for (size_t i = 0; i < in.size();) {
        const char c = in[i];
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x80 || !keepLetters) {
            // Explicit ASCII ranges: the same as the old rule's std::isalnum
            // in the "C" locale this program always runs in, without
            // depending on it.
            const bool ascii_ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
            if (ascii_ok || c == ' ' || c == '_' || c == '-') s += c;
            ++i;
            continue;
        }
        const size_t len = KeptWalletNameCharLength(in, i);
        if (len == 0) { ++i; continue; }
        s.append(in, i, len);
        i += len;
    }

    // Trim spaces
    auto l = s.find_first_not_of(' ');
    auto r = s.find_last_not_of(' ');
    if (l == std::string::npos) return {};
    s = s.substr(l, r - l + 1);
    
    // Collapse runs of spaces
    std::string out;
    out.reserve(s.size());
    bool space = false;
    for (char c : s) {
        if (c == ' ') {
            if (!space) {
                out.push_back(' ');
                space = true;
            }
        } else {
            out.push_back(c);
            space = false;
        }
    }
    
    // Limit length and avoid reserved names
    if (keepLetters) {
        // At most 64 characters (what the desktop app accepts) and 200 bytes
        // (so "shielded_notes_<name>.sqlite-wal" stays under the 255-byte
        // file name limit), cut at a character boundary; drop a space the
        // cut leaves at the end (Windows strips it from file names).
        size_t cut = 0, chars = 0;
        while (cut < out.size() && chars < 64) {
            size_t next = cut + 1;
            while (next < out.size() && (static_cast<unsigned char>(out[next]) & 0xC0) == 0x80) ++next;
            if (next > 200) break;
            cut = next;
            ++chars;
        }
        if (cut < out.size()) {
            out.resize(cut);
            while (!out.empty() && out.back() == ' ') out.pop_back();
        }
    } else if (out.length() > 64) {
        out = out.substr(0, 64);
    }

    // Avoid Windows reserved names
    static const std::vector<std::string> reserved = {
        "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };

    std::string upper = out;
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](char ch) { return static_cast<char>(std::toupper(static_cast<unsigned char>(ch))); });

    for (const auto& res : reserved) {
        if (upper == res) {
            out += "_";
            break;
        }
    }

    return out;
}

}  // namespace

std::string WalletManager::sanitize(const std::string& in) {
    return CleanWalletName(in, /*keepLetters=*/true);
}

std::string WalletManager::canonicalWalletName(const std::string& name) {
    return sanitize(name);
}

std::string WalletManager::masterFingerprintHex() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (wallet_locked_ || master_seed_.size() != 64) return {};
    try {
        const auto h160 = dinero::crypto::HDKeychain::fromSeed(master_seed_).getHash160();
        char hex[9];
        std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x", h160[0], h160[1], h160[2], h160[3]);
        return hex;
    } catch (...) {
        return {};
    }
}

void WalletManager::rememberFingerprint(const std::string& name, uint32_t fingerprint) {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (!registry_db_) return;
    const uint8_t blob[4] = {static_cast<uint8_t>(fingerprint >> 24), static_cast<uint8_t>(fingerprint >> 16),
                             static_cast<uint8_t>(fingerprint >> 8), static_cast<uint8_t>(fingerprint)};
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(registry_db_, "UPDATE wallets SET fingerprint = ?1 WHERE name = ?2", -1, &stmt,
                           nullptr) != SQLITE_OK) {
        if (stmt) sqlite3_finalize(stmt);
        return;
    }
    sqlite3_bind_blob(stmt, 1, blob, sizeof(blob), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE) WLOG_WARN("Could not record the fingerprint of wallet '" + name + "'");
    sqlite3_finalize(stmt);
}

std::string WalletManager::recordOpenWalletFingerprint() {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    const std::string fingerprint = masterFingerprintHex();
    if (fingerprint.empty() || current_.empty()) return fingerprint;
    const auto recorded = listWalletFingerprints();
    if (const auto it = recorded.find(current_); it == recorded.end() || it->second != fingerprint)
        rememberFingerprint(current_, static_cast<uint32_t>(std::stoul(fingerprint, nullptr, 16)));
    return fingerprint;
}

std::map<std::string, std::string> WalletManager::listWalletFingerprints() const {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    std::map<std::string, std::string> out;
    if (!registry_db_) return out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(registry_db_, "SELECT name, fingerprint FROM wallets", -1, &stmt, nullptr) != SQLITE_OK) {
        if (stmt) sqlite3_finalize(stmt);
        return out;
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const auto* blob = static_cast<const uint8_t*>(sqlite3_column_blob(stmt, 1));
        if (!name || !blob || sqlite3_column_bytes(stmt, 1) != 4) continue;
        char hex[9];
        std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x", blob[0], blob[1], blob[2], blob[3]);
        out[name] = hex;
    }
    sqlite3_finalize(stmt);
    return out;
}

void WalletManager::unload() {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (!hasActiveWallet()) {
        return;
    }
    WLOG_INFO("[UNLOAD] Unloading wallet: " + current_);
    close();
}

int WalletManager::getWalletId(const std::string& name) const {
    sqlite3_stmt* stmt;
    const char* sql = "SELECT id FROM wallets WHERE name = ?";
    
    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return -1;
    }
    
    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_STATIC);
    
    int wallet_id = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        wallet_id = sqlite3_column_int(stmt, 0);
    }
    
    sqlite3_finalize(stmt);
    return wallet_id;
}

void WalletManager::setCurrentWallet(const std::string& name, int wallet_id) {
    std::lock_guard<std::recursive_mutex> database_lock(database_lifecycle_mutex_);
    if (database_leases_ != 0) throw std::logic_error("Cannot select wallet during database delivery");
    AdvanceDatabaseSession();
    current_ = name;
    current_wallet_id_ = wallet_id;
}

// Static SQLite helper methods
void WalletManager::exec(sqlite3* db, const char* sql) {
    char* err_msg = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        std::string error = err_msg ? err_msg : "Unknown SQLite error";
        sqlite3_free(err_msg);
        throw std::runtime_error("SQLite error: " + error);
    }
}

int WalletManager::getUserVersion(sqlite3* db) {
    sqlite3_stmt* stmt;
    int rc = sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return 0;
    
    int version = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        version = sqlite3_column_int(stmt, 0);
    }
    
    sqlite3_finalize(stmt);
    return version;
}

void WalletManager::setUserVersion(sqlite3* db, int version) {
    std::string sql = "PRAGMA user_version = " + std::to_string(version);
    exec(db, sql.c_str());
}

bool WalletManager::tableExists(sqlite3* db, const char* name) {
    sqlite3_stmt* stmt;
    const char* sql = "SELECT name FROM sqlite_master WHERE type='table' AND name=?";
    
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return false;
    
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    bool exists = (sqlite3_step(stmt) == SQLITE_ROW);
    
    sqlite3_finalize(stmt);
    return exists;
}

bool WalletManager::columnExists(sqlite3* db, const char* table, const char* col) {
    std::string sql = "PRAGMA table_info(" + std::string(table) + ")";
    sqlite3_stmt* stmt;
    
    int rc = sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return false;
    
    bool exists = false;
    auto toLower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    const std::string expected_col = toLower(col ? col : "");
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* column_name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (column_name && toLower(column_name) == expected_col) {
            exists = true;
            break;
        }
    }
    
    sqlite3_finalize(stmt);
    return exists;
}

void WalletManager::assertNoRetiredLegacyCoinTypeInWalletDatabase(const std::string& wallet_name) const {
    if (!db_) {
        return;
    }

    struct ScanTarget {
        const char* table;
        const char* column;
    };

    const ScanTarget targets[] = {
        {"imported_descriptors", "descriptor"},
        {"imported_descriptors", "derivation_path_prefix"},
        {"address_derivation_paths", "derivation_path"},
        {"taproot_key_mapping", "derivation_path"},
        {"wallet_keys", "derivation_path"},
        {"wallet_addresses", "derivation_path"},
    };

    for (const auto& target : targets) {
        if (!tableExists(db_, target.table) || !columnExists(db_, target.table, target.column)) {
            continue;
        }

        const std::string sql =
            std::string("SELECT ") + target.column + " FROM " + target.table +
            " WHERE " + target.column + " LIKE '%" +
            std::to_string(dinero::wallet::RETIRED_LEGACY_COIN_TYPE) + "%' LIMIT 100";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error("Failed to scan wallet for retired coin type: " +
                                     std::string(sqlite3_errmsg(db_)));
        }

        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char* value_cstr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            const std::string value = value_cstr ? value_cstr : "";
            if (dinero::wallet::TextContainsRetiredLegacyCoinTypePathComponent(value)) {
                sqlite3_finalize(stmt);
                throw std::runtime_error(
                    "Refusing to load wallet '" + wallet_name + "': " +
                    dinero::wallet::RetiredLegacyCoinTypeError(
                        std::string("retired path found in ") +
                        target.table + "." + target.column) +
                    ". "
                    "restore/rederive with coin_type 1448."
                );
            }
        }

        sqlite3_finalize(stmt);
    }
}

namespace {
std::atomic<void (*)() noexcept> g_decrypted_views_cleared{nullptr};
void ClearDecryptedViews() noexcept {
    if (auto* hook = g_decrypted_views_cleared.load()) hook();
}
}
void WalletManager::SetDecryptedViewsClearedHook(void (*hook)() noexcept) noexcept {
    g_decrypted_views_cleared.store(hook);
}

void WalletManager::AdvanceDatabaseSession() noexcept {
    ClearDecryptedViews();
    // Exhaustion must not reuse an identity while a queued job still owns it.
    if (database_session_ == UINT64_MAX) std::terminate();
    ++database_session_;
}

WalletManager::DatabaseLease::DatabaseLease(WalletManager& owner)
    : owner_(owner), lock_(owner.database_lifecycle_mutex_),
      thread_(std::this_thread::get_id()), db_(owner.db_), name_(owner.current_),
      session_(owner.database_session_) {
    if (db_) {
        sqlite_mutex_ = sqlite3_db_mutex(db_);
        if (!sqlite_mutex_) throw std::runtime_error("Wallet database requires serialized SQLite");
        sqlite3_mutex_enter(sqlite_mutex_);
        if (!sqlite3_get_autocommit(db_) && owner_.database_leases_ == 0) {
            sqlite3_mutex_leave(sqlite_mutex_);
            throw std::runtime_error("Wallet database already has an active transaction");
        }
    }
    ++owner_.database_leases_;
}

std::array<uint8_t, 32> WalletManager::DatabaseLease::ReadDeliveryIdentity() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Wallet identity read used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Wallet identity read ownership unavailable");
    sqlite3_stmt* raw = nullptr;
    const int prepared = sqlite3_prepare_v2(db_, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1", -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    if (prepared != SQLITE_OK || sqlite3_step(raw) != SQLITE_ROW ||
        sqlite3_column_type(raw, 0) != SQLITE_BLOB || sqlite3_column_bytes(raw, 0) != 32)
        throw std::runtime_error("Existing wallet identity unavailable");
    const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(raw, 0));
    if (!bytes) throw std::runtime_error("Existing wallet identity unavailable");
    std::array<uint8_t, 32> identity{};
    std::copy_n(bytes, identity.size(), identity.begin());
    if (sqlite3_step(raw) != SQLITE_DONE ||
        std::all_of(identity.begin(), identity.end(), [](uint8_t b) { return b == 0; }))
        throw std::runtime_error("Existing wallet identity malformed or incomplete");
    return identity;
}

std::array<uint8_t,32> WalletManager::DatabaseLease::RpcBinding() {
    // The existing checked identity reader validates this exact lease/thread
    // and requires an existing identity. No enrollment or database writes.
    const auto identity=ReadDeliveryIdentity();
    if(!owner_.rpc_instance_id_) {
        std::array<uint8_t,32> instance{};
        if(RAND_bytes(instance.data(),static_cast<int>(instance.size()))!=1 ||
            std::all_of(instance.begin(),instance.end(),[](uint8_t x){return x==0;}))
            throw std::runtime_error("Wallet RPC instance identity unavailable");
        owner_.rpc_instance_id_=instance;
    }
    // This identifies request intent, not RPC authorization or key ownership.
    // A fresh manager/process has a fresh random identity; open/close changes
    // the existing monotonic session. Never serialize pointers or key material.
    std::string material="Dinero/Orchard/RpcWalletBinding/v1";
    material.append(reinterpret_cast<const char*>(owner_.rpc_instance_id_->data()),32);
    material.append(reinterpret_cast<const char*>(identity.data()),32);
    const auto number=[&](uint64_t value){for(unsigned i=0;i<8;++i)material.push_back(char(value>>(8*i)));};
    number(session_);number(name_.size());material.append(name_);
    std::array<uint8_t,32> binding{};
    if(!::SHA256(reinterpret_cast<const uint8_t*>(material.data()),material.size(),binding.data()))
        throw std::runtime_error("Wallet RPC binding unavailable");
    return binding;
}


std::string WalletManager::DatabaseLease::EnsureDeliveryIdentity() {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Wallet delivery identity used on another thread");
    if (!db_ || name_.empty() || !sqlite3_get_autocommit(db_))
        throw std::runtime_error("Wallet delivery identity ownership unavailable");
    if (TypedTransparentState() != WalletManager::LegacyTransparentState::Absent) {
        // A marked migration may never recover from a missing ID by silently
        // minting a new one. Exact typed delivery must retain the first ID.
        const auto id = ReadDeliveryIdentity();
        static constexpr char hex[] = "0123456789abcdef";
        std::string result = "DNWI01:";
        for (auto byte : id) { result += hex[byte >> 4]; result += hex[byte & 15]; }
        return result;
    }
    struct Statement {
        sqlite3_stmt* stmt = nullptr;
        Statement(sqlite3* db, const char* sql) {
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
                sqlite3_finalize(stmt);
                throw std::runtime_error("Wallet delivery identity prepare failed");
            }
        }
        ~Statement() { sqlite3_finalize(stmt); }
    };
    const auto sql = [&](const char* text) {
        if (sqlite3_exec(db_, text, nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error("Wallet delivery identity SQL failed");
    };
    sql("PRAGMA synchronous=FULL");
    {
        Statement policy(db_, "PRAGMA synchronous");
        if (sqlite3_step(policy.stmt) != SQLITE_ROW || sqlite3_column_int(policy.stmt, 0) != 2 ||
            sqlite3_step(policy.stmt) != SQLITE_DONE)
            throw std::runtime_error("Wallet delivery identity durability unavailable");
    }
    sql("BEGIN IMMEDIATE"); // Failed BEGIN never adopts another transaction.
    try {
        { Statement selected(db_, "SELECT id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(selected.stmt) != SQLITE_ROW || sqlite3_step(selected.stmt) != SQLITE_DONE)
              throw std::runtime_error("Wallet delivery identity metadata unavailable"); }
        bool column = false;
        { Statement columns(db_, "PRAGMA table_info(wallet_meta)");
          int rc;
          while ((rc = sqlite3_step(columns.stmt)) == SQLITE_ROW) {
              const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(columns.stmt, 1));
              if (name && std::string_view(name) == "runtime_delivery_id") column = true;
          }
          if (rc != SQLITE_DONE) throw std::runtime_error("Wallet delivery identity schema read failed"); }
        if (!column) sql("ALTER TABLE wallet_meta ADD COLUMN runtime_delivery_id BLOB");
        std::array<unsigned char, 32> id{};
        bool create = false;
        { Statement read(db_, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(read.stmt) != SQLITE_ROW)
              throw std::runtime_error("Wallet delivery identity read failed");
          create = sqlite3_column_type(read.stmt, 0) == SQLITE_NULL;
          if (!create) {
              if (sqlite3_column_type(read.stmt, 0) != SQLITE_BLOB || sqlite3_column_bytes(read.stmt, 0) != int(id.size()))
                  throw std::runtime_error("Wallet delivery identity malformed");
              const auto* bytes = sqlite3_column_blob(read.stmt, 0);
              if (!bytes) throw std::runtime_error("Wallet delivery identity read failed");
              std::memcpy(id.data(), bytes, id.size());
          }
          if (sqlite3_step(read.stmt) != SQLITE_DONE)
              throw std::runtime_error("Wallet delivery identity read failed"); }
        if (create && RAND_bytes(id.data(), int(id.size())) != 1)
            throw std::runtime_error("Wallet delivery identity randomness unavailable");
        if (std::all_of(id.begin(), id.end(), [](auto byte) { return byte == 0; }))
            throw std::runtime_error("Wallet delivery identity malformed");
        if (create) {
            Statement write(db_, "UPDATE wallet_meta SET runtime_delivery_id=? WHERE id=1 AND runtime_delivery_id IS NULL");
            if (sqlite3_bind_blob(write.stmt, 1, id.data(), int(id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
                sqlite3_step(write.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1)
                throw std::runtime_error("Wallet delivery identity write failed");
        }
        static constexpr char hex[] = "0123456789abcdef";
        std::string result = "DNWI01:";
        for (auto byte : id) { result += hex[byte >> 4]; result += hex[byte & 15]; }
        sql("COMMIT");
        return result; // No allocation or diagnostics after the durable commit.
    } catch (...) {
        if (!sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        throw;
    }
}

namespace {
struct LegacyMigrationStatement {
    sqlite3_stmt* stmt = nullptr;
    LegacyMigrationStatement(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_finalize(stmt);
            throw std::runtime_error("Legacy wallet migration SQL unavailable");
        }
    }
    ~LegacyMigrationStatement() { sqlite3_finalize(stmt); }
};

bool LegacyMigrationColumn(sqlite3* db, std::string_view target) {
    LegacyMigrationStatement columns(db, "PRAGMA table_info(wallet_meta)");
    bool found = false;
    size_t rows = 0;
    int rc;
    while ((rc = sqlite3_step(columns.stmt)) == SQLITE_ROW) {
        if (sqlite3_column_type(columns.stmt, 1) != SQLITE_TEXT)
            throw std::runtime_error("Legacy wallet metadata schema malformed");
        const auto* bytes = static_cast<const char*>(sqlite3_column_blob(columns.stmt, 1));
        const int length = sqlite3_column_bytes(columns.stmt, 1);
        if (!bytes || length <= 0) throw std::runtime_error("Legacy wallet metadata schema malformed");
        if (std::string_view(bytes, length) == target) {
            if (found) throw std::runtime_error("Legacy wallet metadata column duplicated");
            found = true;
        }
        ++rows;
    }
    if (rc != SQLITE_DONE || !rows) throw std::runtime_error("Legacy wallet metadata schema unavailable");
    return found;
}

void LegacyMigrationExec(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        throw std::runtime_error("Legacy wallet migration SQL failed");
}

uint32_t LegacyMigrationHeight(sqlite3* db, const char* sql) {
    LegacyMigrationStatement statement(db, sql);
    if (sqlite3_step(statement.stmt) != SQLITE_ROW ||
        sqlite3_column_type(statement.stmt, 0) != SQLITE_INTEGER ||
        sqlite3_column_int64(statement.stmt, 0) < 0 ||
        sqlite3_column_int64(statement.stmt, 0) > UINT32_MAX)
        throw std::runtime_error("Legacy wallet recovery height unavailable");
    const auto height = static_cast<uint32_t>(sqlite3_column_int64(statement.stmt, 0));
    if (sqlite3_step(statement.stmt) != SQLITE_DONE)
        throw std::runtime_error("Legacy wallet recovery height malformed");
    return height;
}
}

WalletManager::LegacyTransparentState
WalletManager::DatabaseLease::LegacyTransparentState() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Legacy wallet migration state used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Legacy wallet migration state ownership unavailable");
    if (!LegacyMigrationColumn(db_, "runtime_legacy_transparent_state_v1"))
        return WalletManager::LegacyTransparentState::Absent;
    LegacyMigrationStatement state(db_,
        "SELECT runtime_legacy_transparent_state_v1 FROM wallet_meta WHERE id=1");
    if (sqlite3_step(state.stmt) != SQLITE_ROW ||
        sqlite3_column_type(state.stmt, 0) != SQLITE_TEXT)
        throw std::runtime_error("Legacy wallet migration state malformed");
    const auto* bytes = static_cast<const char*>(sqlite3_column_blob(state.stmt, 0));
    const int length = sqlite3_column_bytes(state.stmt, 0);
    if (!bytes || length <= 0) throw std::runtime_error("Legacy wallet migration state malformed");
    const std::string value(bytes, length);
    if (sqlite3_step(state.stmt) != SQLITE_DONE)
        throw std::runtime_error("Legacy wallet migration state malformed");
    if (value == "pending") return WalletManager::LegacyTransparentState::Pending;
    if (value == "complete") return WalletManager::LegacyTransparentState::Complete;
    throw std::runtime_error("Legacy wallet migration state malformed");
}

bool WalletManager::DatabaseLease::HasOrchardOwnerState() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Orchard owner check used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Orchard owner check ownership unavailable");
    {
        LegacyMigrationStatement settings(db_,
            "SELECT key FROM settings WHERE key IN ('orchard_account_catalog_v1','wallet_initial_owner_v1')");
        if (sqlite3_step(settings.stmt) == SQLITE_ROW) return true;
    }
    LegacyMigrationStatement tables(db_,
        "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
        "('orchard_wallet_schema','orchard_wallet_snapshots','orchard_wallet_retained','shielded_state_v1')");
    return sqlite3_step(tables.stmt) == SQLITE_ROW;
}

std::optional<uint32_t>
WalletManager::DatabaseLease::SealedFreshBirthHeight(uint64_t expected_session) const {
    if (thread_ != std::this_thread::get_id() || !db_ || name_.empty() || owner_.db_ != db_ ||
        expected_session != session_ || owner_.database_session_ != session_)
        throw std::runtime_error("Fresh birth ownership unavailable");
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT value FROM settings WHERE key=?", -1, &stmt, nullptr) != SQLITE_OK)
        throw std::runtime_error("Fresh birth record unreadable");
    sqlite3_bind_text(stmt, 1, kFreshBirthSetting, -1, SQLITE_STATIC);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) { sqlite3_finalize(stmt); return std::nullopt; }
    if (rc != SQLITE_ROW || sqlite3_column_type(stmt, 0) != SQLITE_TEXT) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("Fresh birth record malformed");
    }
    const std::string hex(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)),
                          sqlite3_column_bytes(stmt, 0));
    sqlite3_finalize(stmt);
    std::vector<uint8_t> bytes;
    if (!util::unhex(hex, bytes)) throw std::runtime_error("Fresh birth record encoding invalid");
    owner_.checkUnlockTimeout();
    if (owner_.wallet_locked_ || owner_.master_seed_.size() != 64)
        throw std::runtime_error("Fresh birth record requires the unlocked seed");
    struct Secret { std::string value; ~Secret() { secureClearString(value); } }
        key{FreshBirthKey(owner_.master_seed_)}, plain;
    plain.value = owner_.decryptData(std::string(bytes.begin(), bytes.end()), key.value);
    if (plain.value.size() != 6 + 64 + 8 || plain.value.substr(0, 6) != "DNFB01")
        throw std::runtime_error("Fresh birth payload invalid");
    sqlite3_stmt* id = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1", -1, &id, nullptr) != SQLITE_OK)
        throw std::runtime_error("Fresh birth identity unreadable");
    rc = sqlite3_step(id);
    const bool identity_ok = rc == SQLITE_ROW && sqlite3_column_type(id, 0) == SQLITE_BLOB &&
        sqlite3_column_bytes(id, 0) == 32 &&
        plain.value.substr(6, 64) == util::hex(std::vector<uint8_t>(
            static_cast<const uint8_t*>(sqlite3_column_blob(id, 0)),
            static_cast<const uint8_t*>(sqlite3_column_blob(id, 0)) + 32));
    sqlite3_finalize(id);
    if (!identity_ok) throw std::runtime_error("Fresh birth identity mismatch");
    const auto height_hex = plain.value.substr(70, 8);
    if (height_hex.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::runtime_error("Fresh birth height invalid");
    return static_cast<uint32_t>(std::stoul(height_hex, nullptr, 16));
}

std::optional<uint32_t>
WalletManager::DatabaseLease::SealedFreshOrdinaryBirthHeight(uint64_t expected_session) const {
    const auto birth=SealedFreshBirthHeight(expected_session);
    if(!birth)return std::nullopt;
    if(!sqlite3_get_autocommit(db_))
        throw std::runtime_error("Fresh ordinary inventory requires its own transaction");
    IssuedAddressTransaction transaction(db_);
    const auto has_rows=[&](const char* table) {
        if(!NativeTablePresent(db_,table))return false;
        const std::string sql=std::string("SELECT 1 FROM ")+table+" LIMIT 1";
        IssuedStatement q(db_,sql.c_str());
        const int rc=sqlite3_step(q.value.get());
        if(rc==SQLITE_ROW)return true;
        IssuanceCheck(db_,rc,SQLITE_DONE);
        return false;
    };
    // A recovery-word import into this wallet can only preserve the birth
    // seal when it reproduces the active seed. These tables instead carry
    // independently supplied keys or descriptors, including watch-only ones.
    for(const char* table:{"imported_keys","taproot_keys","imported_descriptors",
                           "imported_descriptor_addresses","covenant_descriptors"})
        if(has_rows(table))return std::nullopt;

    // Authenticate every HD path against the unlocked seed, including the
    // address and watch-script companions. Then reject address rows without
    // a proved HD path; imports must never inherit the wallet's birthday.
    AuthenticateHdInventory(db_,owner_.master_seed_);
    {
        IssuedStatement extra(db_,"SELECT 1 FROM addresses a LEFT JOIN address_derivation_paths p "
            "ON p.address=a.address WHERE p.address IS NULL LIMIT 1");
        const int rc=sqlite3_step(extra.value.get());
        if(rc==SQLITE_ROW)return std::nullopt;
        IssuanceCheck(db_,rc,SQLITE_DONE);
    }
    std::map<std::vector<uint8_t>,std::string> proved_scripts;
    {
        IssuedStatement hd(db_,"SELECT script_pubkey,derivation_path FROM address_derivation_paths");
        int rc;
        while((rc=sqlite3_step(hd.value.get()))==SQLITE_ROW) {
            auto* q=hd.value.get();
            if(sqlite3_column_type(q,0)!=SQLITE_TEXT || sqlite3_column_type(q,1)!=SQLITE_TEXT)
                throw std::runtime_error("Fresh ordinary HD path malformed");
            const auto* script=static_cast<const char*>(sqlite3_column_blob(q,0));
            const auto* path=static_cast<const char*>(sqlite3_column_blob(q,1));
            const int script_len=sqlite3_column_bytes(q,0),path_len=sqlite3_column_bytes(q,1);
            if(!script || !path || script_len<=0 || path_len<=0)
                throw std::runtime_error("Fresh ordinary HD path empty");
            std::vector<uint8_t> decoded;
            if(!util::unhex(std::string(script,script_len),decoded) || decoded.empty())
                throw std::runtime_error("Fresh ordinary HD script malformed");
            proved_scripts.emplace(std::move(decoded),std::string(path,path_len));
        }
        IssuanceCheck(db_,rc,SQLITE_DONE);
    }

    // Generated P2MR addresses live in a separate key store and have only a
    // watch-script companion. An imported P2MR seed can claim the same path,
    // so a path string alone proves nothing: decrypt and rederive each seed.
    const auto pq_path=owner_.GetV7P2MRStorePath();
    if(pq_path.empty())throw std::runtime_error("Fresh ordinary PQ path unavailable");
    std::error_code error;
    const auto status=wallet::Utf8SymlinkStatus(pq_path,error);
    if(error && error!=std::errc::no_such_file_or_directory)
        throw std::runtime_error("Fresh ordinary PQ storage unavailable");
    if(std::filesystem::exists(status)) {
        wallet::V7P2MRStore store;
        if(store.OpenExistingReadOnly(pq_path)!=wallet::V7P2MRStore::OpenResult::Ok)
            throw std::runtime_error("Fresh ordinary PQ storage invalid");
        const auto rows=store.CaptureKeysByWallet(owner_.current_wallet_id_);
        if(!rows.empty()) {
            auto initial=owner_.loadOwnedPqMaster(owner_.master_seed_);
            struct ClearInitial {std::optional<std::array<uint8_t,32>>& value;
                ~ClearInitial(){if(value)OPENSSL_cleanse(value->data(),value->size());}} clear_initial{initial};
            if(!initial || (owner_.pq_master_key_loaded_ &&
                CRYPTO_memcmp(initial->data(),owner_.pq_master_key_.data(),32)!=0))
                throw std::runtime_error("Fresh ordinary PQ master unavailable");
            const auto parse_path=[](std::string_view path)->std::optional<std::array<uint32_t,3>> {
                constexpr std::string_view prefix="m/88'/1448'/";
                if(!path.starts_with(prefix))return std::nullopt;
                path.remove_prefix(prefix.size());
                std::array<uint32_t,3> parts{};
                for(size_t i=0;i<parts.size();++i) {
                    if(path.empty() || path.front()<'0' || path.front()>'9')return std::nullopt;
                    uint64_t value=0;size_t digits=0;
                    while(digits<path.size() && path[digits]>='0' && path[digits]<='9') {
                        value=value*10+uint32_t(path[digits++]-'0');
                        if(value>0x7fffffff)return std::nullopt;
                    }
                    if(digits>1 && path.front()=='0')return std::nullopt;
                    parts[i]=uint32_t(value);path.remove_prefix(digits);
                    const std::string_view separator=i==0?"'/":i==1?"/":"";
                    if(!path.starts_with(separator))return std::nullopt;
                    path.remove_prefix(separator.size());
                }
                if(!path.empty() || parts[1]>1)return std::nullopt;
                return parts;
            };
            for(const auto& record:rows) {
                const auto& row=record.metadata;
                const auto parts=parse_path(row.derivation_path);
                if(!parts || row.wallet_id!=owner_.current_wallet_id_)return std::nullopt;
                auto material=owner_.DeriveV7Bip32Material((*parts)[0],(*parts)[1],(*parts)[2]);
                if(!material)return std::nullopt;
                struct ClearMaterial {WalletManager::V7Bip32Material& value;
                    ~ClearMaterial(){OPENSSL_cleanse(value.private_key.data(),value.private_key.size());
                        OPENSSL_cleanse(value.chain_code.data(),value.chain_code.size());}} clear_material{*material};
                struct ClearSeed {std::array<uint8_t,32> value;
                    ~ClearSeed(){OPENSSL_cleanse(value.data(),value.size());}} expected{
                        wallet::pq::DerivePQSeed(material->private_key,material->chain_code,row.leaf_index)};
                wallet::SecureSeed plaintext;
                const auto& encrypted=record.encrypted_seed;
                if(wallet::OpenSeedSecure(encrypted.ciphertext,encrypted.nonce,encrypted.tag,*initial,&plaintext)!=wallet::AeadOpenResult::Ok)
                    throw std::runtime_error("Fresh ordinary PQ seed authentication failed");
                if(CRYPTO_memcmp(plaintext.bytes().data(),expected.value.data(),32)!=0)
                    return std::nullopt;
                wallet::SecureKeypair pair(consensus::pq::ml_dsa_65::KeygenFromSeed(plaintext.bytes()));
                const auto root=wallet::pq::ComputeSingleLeafMerkleRoot(consensus::pq::SCHEME_ID_ML_DSA_65,pair.pubkey());
                const auto decoded=wallet::DecodeP2MRAddress(row.address);
                if(pair.pubkey()!=row.pubkey || root!=row.merkle_root || !decoded || decoded->merkle_root!=root)
                    throw std::runtime_error("Fresh ordinary PQ address binding invalid");
                const auto script=wallet::BuildP2MRScriptPubKey(root);
                if(!proved_scripts.emplace(script,row.derivation_path).second)
                    throw std::runtime_error("Fresh ordinary PQ script collision");
            }
        }
    }
    {
        IssuedStatement watch(db_,"SELECT script_pubkey,path,is_change FROM watch_scripts");
        int rc;
        while((rc=sqlite3_step(watch.value.get()))==SQLITE_ROW) {
            auto* q=watch.value.get();
            const auto* script=static_cast<const uint8_t*>(sqlite3_column_blob(q,0));
            const auto* path=static_cast<const char*>(sqlite3_column_blob(q,1));
            const int script_len=sqlite3_column_bytes(q,0),path_len=sqlite3_column_bytes(q,1);
            if(sqlite3_column_type(q,0)!=SQLITE_BLOB || sqlite3_column_type(q,1)!=SQLITE_TEXT ||
               sqlite3_column_type(q,2)!=SQLITE_INTEGER || !script || !path || script_len<=0 || path_len<=0)
                throw std::runtime_error("Fresh ordinary watch script malformed");
            const std::vector<uint8_t> key(script,script+script_len);
            const auto proved=proved_scripts.find(key);
            if(proved==proved_scripts.end() || proved->second!=std::string(path,path_len))
                return std::nullopt;
        }
        IssuanceCheck(db_,rc,SQLITE_DONE);
    }
    transaction.Commit();
    return birth;
}

std::optional<uint32_t>
WalletManager::DatabaseLease::UnenrolledLegacyTransparentScanHeight() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Legacy wallet enrollment check used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Legacy wallet enrollment check ownership unavailable");
    if (LegacyTransparentState() != WalletManager::LegacyTransparentState::Absent)
        return std::nullopt;
    if (LegacyMigrationColumn(db_, "runtime_delivery_id")) {
        LegacyMigrationStatement identity(db_,
            "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
        if (sqlite3_step(identity.stmt) != SQLITE_ROW)
            throw std::runtime_error("Legacy wallet identity metadata unavailable");
        const int type = sqlite3_column_type(identity.stmt, 0);
        if (type != SQLITE_NULL &&
            (type != SQLITE_BLOB || sqlite3_column_bytes(identity.stmt, 0) != 32))
            throw std::runtime_error("Legacy wallet identity malformed");
        if (type == SQLITE_BLOB) {
            const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(identity.stmt, 0));
            if (!bytes || std::all_of(bytes, bytes + 32, [](uint8_t byte) { return byte == 0; }))
                throw std::runtime_error("Legacy wallet identity malformed");
        }
        if (sqlite3_step(identity.stmt) != SQLITE_DONE)
            throw std::runtime_error("Legacy wallet identity metadata malformed");
        if (type != SQLITE_NULL) return std::nullopt;
    }
    { LegacyMigrationStatement settings(db_,
          "SELECT key FROM settings WHERE key IN "
          "('orchard_account_catalog_v1','wallet_initial_owner_v1')");
      const int rc = sqlite3_step(settings.stmt);
      if (rc == SQLITE_ROW) return std::nullopt;
      if (rc != SQLITE_DONE) throw std::runtime_error("Legacy wallet owner metadata unavailable"); }
    { LegacyMigrationStatement tables(db_,
          "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
          "('orchard_wallet_schema','orchard_wallet_snapshots','orchard_wallet_retained','shielded_state_v1')");
      const int rc = sqlite3_step(tables.stmt);
      if (rc == SQLITE_ROW) return std::nullopt;
      if (rc != SQLITE_DONE) throw std::runtime_error("Legacy wallet Orchard schema unavailable"); }
    return LegacyMigrationHeight(db_,
        "SELECT last_scanned_height FROM sync_meta WHERE id=1");
}

// The v2 full-node index keeps ONE delivery receipt for the whole data folder
// (runtime_index_delivery.cpp, "DNUI01"): a 6-byte magic, a 2-byte
// little-endian identity length, the owning wallet's identity, its progress,
// then SHA-256 of everything before it. Returns the owner an intact receipt
// names. A missing, damaged or differently framed receipt names nobody.
std::optional<std::string> WalletManager::V2IndexReceiptOwner(const dinero::UTXOIndex& index) {
    if (index.IsFullArchiveV3MetadataOnly()) return std::nullopt;
    static constexpr std::string_view magic = "DNUI01";
    const auto receipt = index.GetMetadata("runtime_delivery:v1:receipt");
    if (!receipt || receipt->size() < magic.size() + 2 + SHA256_DIGEST_LENGTH) return std::nullopt;
    const std::string_view payload(receipt->data(), receipt->size() - SHA256_DIGEST_LENGTH);
    std::array<uint8_t, SHA256_DIGEST_LENGTH> digest{};
    if (!::SHA256(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), digest.data()) ||
        std::memcmp(digest.data(), receipt->data() + payload.size(), digest.size()) != 0 ||
        payload.substr(0, magic.size()) != magic)
        return std::nullopt;
    const size_t length = size_t(uint8_t(payload[magic.size()])) |
                          size_t(uint8_t(payload[magic.size() + 1])) << 8;
    if (!length || length > payload.size() - magic.size() - 2) return std::nullopt;
    return std::string(payload.substr(magic.size() + 2, length));
}

namespace {
// This wallet's identity as delivery receipts record it, or nothing when the
// wallet has none. Read-only: an identity is never created here.
std::optional<std::string> ExistingDeliveryIdentityText(sqlite3* db) {
    if (!LegacyMigrationColumn(db, "runtime_delivery_id")) return std::nullopt;
    LegacyMigrationStatement identity(db, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
    if (sqlite3_step(identity.stmt) != SQLITE_ROW)
        throw std::runtime_error("Wallet identity metadata unavailable");
    const int type = sqlite3_column_type(identity.stmt, 0);
    if (type == SQLITE_NULL) return std::nullopt;
    const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(identity.stmt, 0));
    if (type != SQLITE_BLOB || sqlite3_column_bytes(identity.stmt, 0) != 32 || !bytes ||
        std::all_of(bytes, bytes + 32, [](uint8_t byte) { return byte == 0; }))
        throw std::runtime_error("Wallet identity malformed");
    static constexpr char hex[] = "0123456789abcdef";
    std::string text = "DNWI01:";
    for (size_t i = 0; i < 32; ++i) { text += hex[bytes[i] >> 4]; text += hex[bytes[i] & 15]; }
    return text;
}

// Once another wallet owns the folder's single v2 receipt, delivery refuses
// this wallet at every block and its rows stop where it was last served.
bool AnotherWalletOwnsV2Index(const dinero::UTXOIndex& index, sqlite3* db) {
    const auto owner = WalletManager::V2IndexReceiptOwner(index);
    if (!owner) return false;
    const auto identity = ExistingDeliveryIdentityText(db);
    return identity && *identity != *owner;
}

// The snapshot lifecycle leaves its base in the index, also when the snapshot
// was loaded after this manager was bound to a still empty node.
bool V2IndexStartedFromSnapshot(const dinero::UTXOIndex& index) {
    return index.GetMetadata("assumeutxo_lc_base_height").has_value();
}
} // namespace

bool WalletManager::DatabaseLease::LegacyV3UpgradeRequired() const {
    const dinero::UTXOIndex* index = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(owner_.database_lifecycle_mutex_);
        if (!owner_.full_archive_v2_legacy_source_) return false;
        index = owner_.utxo_index_;
    }
    const auto state = LegacyTransparentState();
    if (state == WalletManager::LegacyTransparentState::Pending) return true;
    // Its folder was upgraded once, and has new chain data now.
    if (NativeV3TransparentState() != WalletManager::NativeV3State::Absent) return true;
    if (state == WalletManager::LegacyTransparentState::Absent &&
        UnenrolledLegacyTransparentScanHeight().has_value()) return true;
    // Only the v3 index gives each wallet a receipt of its own, and only an
    // index that was built from the first block can be updated to it.
    return index && !V2IndexStartedFromSnapshot(*index) && AnotherWalletOwnsV2Index(*index, db_);
}

bool WalletManager::DatabaseLease::SecondWalletOnSnapshotNode() const {
    const dinero::UTXOIndex* index = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(owner_.database_lifecycle_mutex_);
        if (!owner_.snapshot_v2_source_ && !owner_.full_archive_v2_legacy_source_) return false;
        index = owner_.utxo_index_;
    }
    return index && V2IndexStartedFromSnapshot(*index) && AnotherWalletOwnsV2Index(*index, db_);
}

void WalletManager::DatabaseLease::RequireLegacyTransparentFinancialReady() const {
    if (LegacyV3UpgradeRequired())
        throw std::runtime_error(WalletManager::kLegacyWalletV3UpgradeRequired);
    if (SecondWalletOnSnapshotNode())
        throw std::runtime_error(WalletManager::kSecondWalletOnSnapshotNode);
    // Either typed v3 class: a native-complete wallet gets the same
    // tip/scan/memory-height publication check as a legacy-complete one.
    const auto state = TypedTransparentState();
    if (state == WalletManager::LegacyTransparentState::Pending)
        throw std::runtime_error("Legacy transparent wallet migration pending");
    if (state == WalletManager::LegacyTransparentState::Complete) {
        (void)ReadDeliveryIdentity();
        const auto tip = LegacyMigrationHeight(db_, "SELECT height FROM tip WHERE rowid=1");
        const auto scan = LegacyMigrationHeight(db_,
            "SELECT last_scanned_height FROM sync_meta WHERE id=1");
        if (tip != scan || owner_.getBlockchainHeight() != tip)
            throw WalletManager::HeightPublicationPending();
    }
}

void WalletManager::DatabaseLease::RequireOrchardWalletReady() const {
    if (LegacyTransparentState() != WalletManager::LegacyTransparentState::Absent)
        throw std::runtime_error("Legacy transparent wallet has no Orchard account catalog");
}

std::string WalletManager::DatabaseLease::BeginLegacyTransparentMigration() {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Legacy wallet migration used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_ ||
        owner_.database_leases_ != 1 || !sqlite3_get_autocommit(db_))
        throw std::runtime_error("Legacy wallet migration ownership unavailable");
    auto seed = CopyRecoverySeed(session_);
    (void)seed;
    LegacyMigrationExec(db_, "PRAGMA synchronous=FULL");
    { LegacyMigrationStatement policy(db_, "PRAGMA synchronous");
      if (sqlite3_step(policy.stmt) != SQLITE_ROW || sqlite3_column_int(policy.stmt, 0) != 2 ||
          sqlite3_step(policy.stmt) != SQLITE_DONE)
          throw std::runtime_error("Legacy wallet migration durability unavailable"); }
    LegacyMigrationExec(db_, "BEGIN IMMEDIATE");
    try {
        { LegacyMigrationStatement selected(db_, "SELECT id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(selected.stmt) != SQLITE_ROW ||
              sqlite3_step(selected.stmt) != SQLITE_DONE)
              throw std::runtime_error("Legacy wallet metadata unavailable"); }
        if (LegacyMigrationColumn(db_, "runtime_legacy_transparent_state_v1"))
            throw std::runtime_error("Legacy wallet migration already enrolled");
        { LegacyMigrationStatement settings(db_,
              "SELECT key FROM settings WHERE key IN ('orchard_account_catalog_v1','wallet_initial_owner_v1')");
          if (sqlite3_step(settings.stmt) != SQLITE_DONE)
              throw std::runtime_error("Legacy wallet already has an Orchard owner"); }
        { LegacyMigrationStatement tables(db_,
              "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
              "('orchard_wallet_schema','orchard_wallet_snapshots','orchard_wallet_retained','shielded_state_v1')");
          if (sqlite3_step(tables.stmt) != SQLITE_DONE)
              throw std::runtime_error("Legacy wallet already has Orchard state"); }
        if (!LegacyMigrationColumn(db_, "runtime_delivery_id"))
            LegacyMigrationExec(db_, "ALTER TABLE wallet_meta ADD COLUMN runtime_delivery_id BLOB");
        { LegacyMigrationStatement old_id(db_,
              "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(old_id.stmt) != SQLITE_ROW ||
              sqlite3_column_type(old_id.stmt, 0) != SQLITE_NULL ||
              sqlite3_step(old_id.stmt) != SQLITE_DONE)
              throw std::runtime_error("Legacy wallet already has a delivery identity"); }
        LegacyMigrationExec(db_,
            "ALTER TABLE wallet_meta ADD COLUMN runtime_legacy_transparent_state_v1 TEXT");
        std::array<unsigned char, 32> id{};
        if (RAND_bytes(id.data(), int(id.size())) != 1 ||
            std::all_of(id.begin(), id.end(), [](auto byte) { return byte == 0; }))
            throw std::runtime_error("Legacy wallet migration randomness unavailable");
        { LegacyMigrationStatement write(db_,
              "UPDATE wallet_meta SET runtime_delivery_id=?,runtime_legacy_transparent_state_v1='pending' "
              "WHERE id=1 AND runtime_delivery_id IS NULL AND runtime_legacy_transparent_state_v1 IS NULL");
          if (sqlite3_bind_blob(write.stmt, 1, id.data(), int(id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
              sqlite3_step(write.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1)
              throw std::runtime_error("Legacy wallet migration enrollment failed"); }
        static constexpr char hex[] = "0123456789abcdef";
        std::string result = "DNWI01:";
        for (auto byte : id) { result += hex[byte >> 4]; result += hex[byte & 15]; }
        LegacyMigrationExec(db_, "COMMIT");
        return result;
    } catch (...) {
        if (!sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        throw;
    }
}

std::string WalletManager::DatabaseLease::BeginLegacyTransparentMigrationV3(
    const dinero::UTXOIndex& metadata_index, uint64_t expected_session) {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("V3 legacy wallet migration used on another thread");
    if (!metadata_index.IsFullArchiveV3MetadataOnly() || owner_.utxo_index_ != nullptr)
        throw std::runtime_error("V3 legacy wallet migration requires detached metadata-only index");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_ ||
        owner_.database_leases_ != 1 || !sqlite3_get_autocommit(db_) ||
        !expected_session || expected_session != session_)
        throw std::runtime_error("V3 legacy wallet migration ownership unavailable");
    auto seed = CopyRecoverySeed(expected_session);
    LegacyMigrationExec(db_, "PRAGMA synchronous=FULL");
    { LegacyMigrationStatement policy(db_, "PRAGMA synchronous");
      if (sqlite3_step(policy.stmt) != SQLITE_ROW || sqlite3_column_int(policy.stmt, 0) != 2 ||
          sqlite3_step(policy.stmt) != SQLITE_DONE)
          throw std::runtime_error("V3 legacy wallet migration durability unavailable"); }
    LegacyMigrationExec(db_, "BEGIN IMMEDIATE");
    try {
        { LegacyMigrationStatement selected(db_, "SELECT id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(selected.stmt) != SQLITE_ROW ||
              sqlite3_step(selected.stmt) != SQLITE_DONE)
              throw std::runtime_error("V3 legacy wallet metadata unavailable"); }
        if (LegacyMigrationColumn(db_, "runtime_legacy_transparent_state_v1"))
            throw std::runtime_error("V3 legacy wallet migration already enrolled");
        { LegacyMigrationStatement settings(db_,
              "SELECT key FROM settings WHERE key IN ('orchard_account_catalog_v1','wallet_initial_owner_v1')");
          if (sqlite3_step(settings.stmt) != SQLITE_DONE)
              throw std::runtime_error("V3 legacy wallet already has an Orchard owner"); }
        { LegacyMigrationStatement tables(db_,
              "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
              "('orchard_wallet_schema','orchard_wallet_snapshots','orchard_wallet_retained','shielded_state_v1')");
          if (sqlite3_step(tables.stmt) != SQLITE_DONE)
              throw std::runtime_error("V3 legacy wallet already has Orchard state"); }
        // The seed and every spendable/imported address are checked in this
        // transaction, before either enrollment field can become durable.
        ValidateRecoveryInventoryInTransaction(*seed);
        if (!LegacyMigrationColumn(db_, "runtime_delivery_id"))
            LegacyMigrationExec(db_, "ALTER TABLE wallet_meta ADD COLUMN runtime_delivery_id BLOB");
        std::array<unsigned char, 32> id{};
        bool create = false;
        { LegacyMigrationStatement old_id(db_,
              "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(old_id.stmt) != SQLITE_ROW)
              throw std::runtime_error("V3 legacy wallet delivery identity unavailable");
          create = sqlite3_column_type(old_id.stmt, 0) == SQLITE_NULL;
          if (!create) {
              if (sqlite3_column_type(old_id.stmt, 0) != SQLITE_BLOB ||
                  sqlite3_column_bytes(old_id.stmt, 0) != int(id.size()))
                  throw std::runtime_error("V3 legacy wallet delivery identity malformed");
              const auto* bytes = sqlite3_column_blob(old_id.stmt, 0);
              if (!bytes) throw std::runtime_error("V3 legacy wallet delivery identity unavailable");
              std::memcpy(id.data(), bytes, id.size());
              if (std::all_of(id.begin(), id.end(), [](auto byte) { return byte == 0; }))
                  throw std::runtime_error("V3 legacy wallet delivery identity malformed");
          }
          if (sqlite3_step(old_id.stmt) != SQLITE_DONE)
              throw std::runtime_error("V3 legacy wallet delivery identity incomplete"); }
        if (create && (RAND_bytes(id.data(), int(id.size())) != 1 ||
            std::all_of(id.begin(), id.end(), [](auto byte) { return byte == 0; })))
            throw std::runtime_error("V3 legacy wallet migration randomness unavailable");
        LegacyMigrationExec(db_,
            "ALTER TABLE wallet_meta ADD COLUMN runtime_legacy_transparent_state_v1 TEXT");
        if (create) {
            LegacyMigrationStatement write(db_,
                "UPDATE wallet_meta SET runtime_delivery_id=?,runtime_legacy_transparent_state_v1='pending' "
                "WHERE id=1 AND runtime_delivery_id IS NULL AND runtime_legacy_transparent_state_v1 IS NULL");
            if (sqlite3_bind_blob(write.stmt, 1, id.data(), int(id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
                sqlite3_step(write.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1)
                throw std::runtime_error("V3 legacy wallet migration enrollment failed");
        } else {
            LegacyMigrationStatement write(db_,
                "UPDATE wallet_meta SET runtime_legacy_transparent_state_v1='pending' "
                "WHERE id=1 AND runtime_delivery_id=? AND runtime_legacy_transparent_state_v1 IS NULL");
            if (sqlite3_bind_blob(write.stmt, 1, id.data(), int(id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
                sqlite3_step(write.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1)
                throw std::runtime_error("V3 legacy wallet migration enrollment failed");
        }
        static constexpr char hex[] = "0123456789abcdef";
        std::string result = "DNWI01:";
        for (auto byte : id) { result += hex[byte >> 4]; result += hex[byte & 15]; }
        LegacyMigrationExec(db_, "COMMIT");
        return result;
    } catch (...) {
        if (!sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        throw;
    }
}

WalletManager::NativeV3State
WalletManager::DatabaseLease::NativeV3TransparentState() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Native wallet migration state used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Native wallet migration state ownership unavailable");
    if (!LegacyMigrationColumn(db_, "runtime_native_v3_state_v1"))
        return WalletManager::NativeV3State::Absent;
    // The column is only ever added in the same transaction that sets it.
    LegacyMigrationStatement state(db_,
        "SELECT runtime_native_v3_state_v1 FROM wallet_meta WHERE id=1");
    if (sqlite3_step(state.stmt) != SQLITE_ROW ||
        sqlite3_column_type(state.stmt, 0) != SQLITE_TEXT)
        throw std::runtime_error("Native wallet migration state malformed");
    const auto* bytes = static_cast<const char*>(sqlite3_column_blob(state.stmt, 0));
    const int length = sqlite3_column_bytes(state.stmt, 0);
    if (!bytes || length <= 0) throw std::runtime_error("Native wallet migration state malformed");
    const std::string value(bytes, length);
    if (sqlite3_step(state.stmt) != SQLITE_DONE)
        throw std::runtime_error("Native wallet migration state malformed");
    if (value == "pending") return WalletManager::NativeV3State::Pending;
    if (value == "complete") return WalletManager::NativeV3State::Complete;
    throw std::runtime_error("Native wallet migration state malformed");
}

WalletManager::LegacyTransparentState
WalletManager::DatabaseLease::TypedTransparentState() const {
    const auto legacy = LegacyTransparentState();
    const auto native = NativeV3TransparentState();
    if (legacy != WalletManager::LegacyTransparentState::Absent &&
        native != WalletManager::NativeV3State::Absent)
        throw std::runtime_error("Wallet carries both legacy and native v3 class markers");
    if (legacy != WalletManager::LegacyTransparentState::Absent) return legacy;
    if (native == WalletManager::NativeV3State::Pending) return WalletManager::LegacyTransparentState::Pending;
    if (native == WalletManager::NativeV3State::Complete) return WalletManager::LegacyTransparentState::Complete;
    return WalletManager::LegacyTransparentState::Absent;
}

bool WalletManager::DatabaseLease::NativeV3Enrollable() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Native wallet eligibility used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Native wallet eligibility ownership unavailable");
    if (LegacyMigrationColumn(db_, "runtime_legacy_transparent_state_v1") || !HasOrchardOwnerState())
        return false;
    { LegacyMigrationStatement catalog(db_,
          "SELECT 1 FROM settings WHERE key='orchard_account_catalog_v1'");
      const int rc = sqlite3_step(catalog.stmt);
      if (rc == SQLITE_DONE) return false;
      if (rc != SQLITE_ROW) throw std::runtime_error("Native wallet catalog metadata unavailable"); }
    if (!LegacyMigrationColumn(db_, "runtime_delivery_id")) return false;
    LegacyMigrationStatement identity(db_, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
    if (sqlite3_step(identity.stmt) != SQLITE_ROW)
        throw std::runtime_error("Native wallet identity metadata unavailable");
    if (sqlite3_column_type(identity.stmt, 0) != SQLITE_BLOB ||
        sqlite3_column_bytes(identity.stmt, 0) != 32) return false;
    const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(identity.stmt, 0));
    return bytes && std::any_of(bytes, bytes + 32, [](uint8_t byte) { return byte != 0; });
}

std::string WalletManager::DatabaseLease::BeginNativeTransparentMigrationV3(
    const dinero::UTXOIndex& metadata_index, uint64_t expected_session) {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("V3 native wallet migration used on another thread");
    if (!metadata_index.IsFullArchiveV3MetadataOnly() || owner_.utxo_index_ != nullptr)
        throw std::runtime_error("V3 native wallet migration requires detached metadata-only index");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_ ||
        owner_.database_leases_ != 1 || !sqlite3_get_autocommit(db_) ||
        !expected_session || expected_session != session_ || owner_.current_wallet_id_ < 0)
        throw std::runtime_error("V3 native wallet migration ownership unavailable");
    auto seed = CopyRecoverySeed(expected_session);
    LegacyMigrationExec(db_, "PRAGMA synchronous=FULL");
    { LegacyMigrationStatement policy(db_, "PRAGMA synchronous");
      if (sqlite3_step(policy.stmt) != SQLITE_ROW || sqlite3_column_int(policy.stmt, 0) != 2 ||
          sqlite3_step(policy.stmt) != SQLITE_DONE)
          throw std::runtime_error("V3 native wallet migration durability unavailable"); }
    LegacyMigrationExec(db_, "BEGIN IMMEDIATE");
    try {
        { LegacyMigrationStatement selected(db_, "SELECT id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(selected.stmt) != SQLITE_ROW ||
              sqlite3_step(selected.stmt) != SQLITE_DONE)
              throw std::runtime_error("V3 native wallet metadata unavailable"); }
        // The legacy column is a class marker; a native wallet never takes it.
        if (LegacyMigrationColumn(db_, "runtime_legacy_transparent_state_v1"))
            throw std::runtime_error("V3 native wallet already carries the legacy class marker");
        if (LegacyMigrationColumn(db_, "runtime_native_v3_state_v1"))
            throw std::runtime_error("V3 native wallet migration already enrolled");
        if (!HasOrchardOwnerState() || !NativeV3Enrollable())
            throw std::runtime_error("V3 native wallet migration requires an Orchard owner and catalog");
        // The sealed birth and Orchard catalog are bound to the existing
        // delivery identity. Keep it; never mint a replacement here.
        if (!LegacyMigrationColumn(db_, "runtime_delivery_id"))
            throw std::runtime_error("V3 native wallet delivery identity unavailable");
        std::array<unsigned char, 32> id{};
        { LegacyMigrationStatement old_id(db_,
              "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
          if (sqlite3_step(old_id.stmt) != SQLITE_ROW ||
              sqlite3_column_type(old_id.stmt, 0) != SQLITE_BLOB ||
              sqlite3_column_bytes(old_id.stmt, 0) != int(id.size()))
              throw std::runtime_error("V3 native wallet delivery identity unavailable");
          const auto* bytes = sqlite3_column_blob(old_id.stmt, 0);
          if (!bytes) throw std::runtime_error("V3 native wallet delivery identity unavailable");
          std::memcpy(id.data(), bytes, id.size());
          if (std::all_of(id.begin(), id.end(), [](auto byte) { return byte == 0; }) ||
              sqlite3_step(old_id.stmt) != SQLITE_DONE)
              throw std::runtime_error("V3 native wallet delivery identity malformed"); }
        // Receive and change pools: the same issued rows (addresses,
        // derivation path and watched script) that issuance writes, for
        // Taproot external and internal (change) 0..N-1. One coverage replay
        // then proves every pooled script, so a send never derives change.
        int64_t receive_first = 0;
        const bool restored = NativeWalletRestored(db_);
        for (const int chain : {0, 1}) {
            LegacyMigrationStatement next(db_,
                "SELECT COALESCE(MAX(idx),-1)+1 FROM addresses WHERE account=0 AND change=?");
            if (sqlite3_bind_int(next.stmt, 1, chain) != SQLITE_OK || sqlite3_step(next.stmt) != SQLITE_ROW ||
                sqlite3_column_type(next.stmt, 0) != SQLITE_INTEGER)
                throw std::runtime_error("V3 native wallet pool index unavailable");
            const auto first = sqlite3_column_int64(next.stmt, 0);
            if (first < 0 || first > INT_MAX || sqlite3_step(next.stmt) != SQLITE_DONE)
                throw std::runtime_error("V3 native wallet pool index invalid");
            if (chain == 0) receive_first = first;
            // v8.2.4: a restored wallet already shows its gap-limit receive
            // rows, which all count as issued. Top the receive pool up so
            // enrollment leaves issuable scripts instead of forcing an
            // immediate extension (a second full replay for a restored seed).
            int end = WalletManager::kNativeV3ReceivePool;
            if (chain == 0 && end - first < WalletManager::kNativeV3PoolLowWater)
                end = int(first) + WalletManager::kNativeV3ReceivePool;
            if (restored) end = std::max(end, int(first) + 2 * int(wallet::kRestoreTaprootGap));
            for (int index = int(first); index < end; ++index) {
                const auto row = DeriveBip86Row(owner_.master_seed_, chain, index, owner_.logger_);
                PersistIssuedAddress(db_, chain, index, row.address, "", "p2tr", row.script_hex,
                    row.script, row.path, row.key, row.internal, row.output);
            }
        }
        // Phase 2 issuance state, in the unguarded pool table: generation 0,
        // sealed by this enrollment's coverage. Receive rows that predate
        // enrollment (index 0, anything already shown) count as issued.
        LegacyMigrationExec(db_, kNativePoolSchema);
        if (NativePoolCount(db_, "SELECT count(*) FROM native_v3_address_pool") != 0)
            throw std::runtime_error("V3 native wallet address pool already populated");
        NativePoolAdopt(db_, 0, receive_first);
        // v8.2.4: the P2MR receive pool joins this first coverage (generation
        // 0), so a restored wallet never needs a second full replay for it.
        if (NativeP2MRDerivable(owner_))
            NativeP2MROpenTarget(db_, 0, owner_.GetV7P2MRStorePath(), owner_.current_wallet_id_);
        // Authenticate the seed and the complete inventory, pool included,
        // before either the pool or the class marker can become durable.
        ValidateRecoveryInventoryInTransaction(*seed);
        LegacyMigrationExec(db_,
            "ALTER TABLE wallet_meta ADD COLUMN runtime_native_v3_state_v1 TEXT");
        { LegacyMigrationStatement write(db_,
              "UPDATE wallet_meta SET runtime_native_v3_state_v1='pending' "
              "WHERE id=1 AND runtime_delivery_id=? AND runtime_native_v3_state_v1 IS NULL");
          if (sqlite3_bind_blob(write.stmt, 1, id.data(), int(id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
              sqlite3_step(write.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1)
              throw std::runtime_error("V3 native wallet migration enrollment failed"); }
        static constexpr char hex[] = "0123456789abcdef";
        std::string result = "DNWI01:";
        for (auto byte : id) { result += hex[byte >> 4]; result += hex[byte & 15]; }
        LegacyMigrationExec(db_, "COMMIT");
        return result;
    } catch (...) {
        if (!sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        throw;
    }
}

namespace {
struct NativePoolLowChains { bool receive = false, change = false; };
NativePoolLowChains NativePoolLow(sqlite3* db) {
    if (!NativePoolPresent(db)) return {true, false};  // adopt; every shown receive row is issued
    const bool restored = NativeWalletRestored(db);
    return {NativePoolUnissuedReceive(db) < WalletManager::kNativeV3PoolLowWater ||
                (restored && NativeTaprootWindow(db, 0).Open()),
            NativePoolUnusedChange(db) < WalletManager::kNativeV3PoolLowWater ||
                (restored && NativeTaprootWindow(db, 1).Open())};
}
} // namespace

bool WalletManager::DatabaseLease::NativeV3PoolNeedsExtension() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Native address pool used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Native address pool ownership unavailable");
    if (LegacyMigrationColumn(db_, "runtime_legacy_transparent_state_v1") ||
        NativeV3TransparentState() != WalletManager::NativeV3State::Complete)
        return false;
    const auto low = NativePoolLow(db_);
    return low.receive || low.change || (NativeP2MRLow(db_) && NativeP2MRDerivable(owner_));
}

std::vector<int64_t> WalletManager::DatabaseLease::NativeP2MRTargetMissing() const {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Native P2MR pool used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Native P2MR pool ownership unavailable");
    return NativeP2MRMissing(db_);
}

std::string WalletManager::DatabaseLease::NativeV3PooledChangeAddress(const RecoverySeed& owner) {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("Native change pool used on another thread");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_)
        throw std::runtime_error("Native change pool ownership unavailable");
    std::vector<std::pair<std::string, std::string>> candidates;
    {
        LegacyMigrationStatement pool(db_,
            "SELECT a.address, a.script_pubkey FROM addresses a WHERE a.account=0 AND a.change=1 "
            "AND NOT EXISTS (SELECT 1 FROM utxos u WHERE u.address=a.address) ORDER BY a.idx");
        int rc;
        while ((rc = sqlite3_step(pool.stmt)) == SQLITE_ROW) {
            const auto* address = reinterpret_cast<const char*>(sqlite3_column_text(pool.stmt, 0));
            const auto* script = reinterpret_cast<const char*>(sqlite3_column_text(pool.stmt, 1));
            if (!address || !script) continue;
            candidates.emplace_back(std::string(address, sqlite3_column_bytes(pool.stmt, 0)),
                                    std::string(script, sqlite3_column_bytes(pool.stmt, 1)));
        }
        if (rc != SQLITE_DONE) throw std::runtime_error("Native change pool unavailable");
    }
    for (const auto& [address, script] : candidates) {
        auto key = ResolveSigningKey(script, owner);
        if (key && key->secret.size() == 32) return address;
    }
    return {};
}

bool WalletManager::DatabaseLease::BeginNativePoolExtensionV3(
    const dinero::UTXOIndex& metadata_index, uint64_t expected_session) {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("V3 native pool extension used on another thread");
    if (!metadata_index.IsFullArchiveV3MetadataOnly() || owner_.utxo_index_ != nullptr)
        throw std::runtime_error("V3 native pool extension requires detached metadata-only index");
    if (!db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_ ||
        owner_.database_leases_ != 1 || !sqlite3_get_autocommit(db_) ||
        !expected_session || expected_session != session_ || owner_.current_wallet_id_ < 0)
        throw std::runtime_error("V3 native pool extension ownership unavailable");
    auto seed = CopyRecoverySeed(expected_session);
    LegacyMigrationExec(db_, "PRAGMA synchronous=FULL");
    { LegacyMigrationStatement policy(db_, "PRAGMA synchronous");
      if (sqlite3_step(policy.stmt) != SQLITE_ROW || sqlite3_column_int(policy.stmt, 0) != 2 ||
          sqlite3_step(policy.stmt) != SQLITE_DONE)
          throw std::runtime_error("V3 native pool extension durability unavailable"); }
    LegacyMigrationExec(db_, "BEGIN IMMEDIATE");
    try {
        if (LegacyMigrationColumn(db_, "runtime_legacy_transparent_state_v1"))
            throw std::runtime_error("V3 native pool extension on a legacy-class wallet");
        if (NativeV3TransparentState() != WalletManager::NativeV3State::Complete)
            throw std::runtime_error("V3 native pool extension requires a native-complete wallet");
        // Every existing pooled script is covered by this sealed receipt's
        // replay (a guarded write would have nulled it). Issuance during the
        // extension relies on exactly that for the older generations.
        if (!NativeOrdinaryReceiptSealed(db_))
            throw std::runtime_error("V3 native pool extension requires a sealed ordinary receipt");
        LegacyMigrationExec(db_, kNativePoolSchema);
        const bool adopted = NativePoolCount(db_, "SELECT count(*) FROM native_v3_address_pool") == 0;
        // A wallet enrolled before the pool existed showed every pooled receive
        // row already: record them all as issued (generation 0).
        if (adopted) NativePoolAdopt(db_, 0, std::numeric_limits<int64_t>::max());
        // Nothing unpooled may remain: every account-0 Taproot row is either
        // issued or a pooled script whose coverage the pool records.
        if (NativePoolCount(db_, "SELECT count(*) FROM addresses WHERE account=0 AND change IN (0,1) "
                "AND type='p2tr' AND lower(script_pubkey) NOT IN (SELECT script_pubkey FROM native_v3_address_pool)") != 0)
            throw std::runtime_error("V3 native pool extension found an unpooled Taproot row");
        const auto low = NativePoolLow(db_);
        const bool p2mr = NativeP2MRLow(db_) && NativeP2MRDerivable(owner_);
        if (!low.receive && !low.change && !p2mr) {
            LegacyMigrationExec(db_, "ROLLBACK");
            return false;
        }
        const auto generation = NativePoolNewestGeneration(db_) + 1;
        for (const int chain : {0, 1}) {
            if ((chain == 0 && !low.receive) || (chain == 1 && !low.change)) continue;
            LegacyMigrationStatement next(db_,
                "SELECT COALESCE(MAX(idx),-1)+1 FROM addresses WHERE account=0 AND change=?");
            if (sqlite3_bind_int(next.stmt, 1, chain) != SQLITE_OK || sqlite3_step(next.stmt) != SQLITE_ROW ||
                sqlite3_column_type(next.stmt, 0) != SQLITE_INTEGER)
                throw std::runtime_error("V3 native pool extension index unavailable");
            const auto first = sqlite3_column_int64(next.stmt, 0);
            if (first < 0 || first > INT_MAX - WalletManager::kNativeV3ReceivePool ||
                sqlite3_step(next.stmt) != SQLITE_DONE)
                throw std::runtime_error("V3 native pool extension index invalid");
            int64_t end = first + WalletManager::kNativeV3ReceivePool;
            if (NativeWalletRestored(db_)) end = std::max(end, NativeTaprootWindow(db_, chain).Target());
            if (end > INT_MAX) throw std::runtime_error("V3 native pool extension index invalid");
            for (int index = int(first); index < int(end); ++index) {
                const auto row = DeriveBip86Row(owner_.master_seed_, chain, index, owner_.logger_);
                // Guarded write: the ordinary receipt is nulled here, in this
                // transaction, together with the return to Pending below.
                PersistIssuedAddress(db_, chain, index, row.address, "", "p2tr", row.script_hex,
                    row.script, row.path, row.key, row.internal, row.output);
                PoolStatement pooled(db_, "INSERT INTO native_v3_address_pool(script_pubkey,address,chain,idx,generation,issued,label) "
                    "VALUES(?,?,?,?,?,0,'')");
                pooled.Text(1, row.script_hex);pooled.Text(2, row.address);pooled.Int(3, chain);
                pooled.Int(4, index);pooled.Int(5, generation);pooled.Done(1);
            }
        }
        // v8.2.4: the P2MR fill of this generation is owed before coverage.
        // A P2MR-only extension writes no guarded row here, so retire the
        // ordinary receipt explicitly (its domain is about to grow).
        if (p2mr) {
            NativeP2MROpenTarget(db_, generation, owner_.GetV7P2MRStorePath(), owner_.current_wallet_id_);
            if (!low.receive && !low.change)
                LegacyMigrationExec(db_, "UPDATE wallet_meta SET runtime_ordinary_invalid=1,"
                    "runtime_ordinary_receipt=NULL WHERE id=1 AND runtime_ordinary_receipt IS NOT NULL");
        }
        // Authenticate the seed and the complete grown inventory before the
        // grown domain or the Pending marker can become durable.
        ValidateRecoveryInventoryInTransaction(*seed);
        { LegacyMigrationStatement write(db_,
              "UPDATE wallet_meta SET runtime_native_v3_state_v1='pending' "
              "WHERE id=1 AND runtime_native_v3_state_v1='complete'");
          if (sqlite3_step(write.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1)
              throw std::runtime_error("V3 native pool extension state change failed"); }
        if (NativeOrdinaryReceiptSealed(db_))
            throw std::runtime_error("V3 native pool extension left a receipt over the old domain");
        LegacyMigrationExec(db_, "COMMIT");
        return true;
    } catch (...) {
        if (!sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        throw;
    }
}

void WalletManager::DatabaseLease::RequireNewIndexCoverageV3(
    const dinero::UTXOIndex& metadata_index, uint64_t expected_session) {
    if (thread_ != std::this_thread::get_id())
        throw std::logic_error("V3 wallet coverage return used on another thread");
    if (!metadata_index.IsFullArchiveV3MetadataOnly() || owner_.utxo_index_ != nullptr ||
        !db_ || name_.empty() || owner_.db_ != db_ || owner_.database_session_ != session_ ||
        owner_.database_leases_ != 1 || !sqlite3_get_autocommit(db_) ||
        !expected_session || expected_session != session_)
        throw std::runtime_error("V3 wallet coverage return ownership unavailable");
    LegacyMigrationExec(db_, "BEGIN IMMEDIATE");
    try {
        if (TypedTransparentState() != WalletManager::LegacyTransparentState::Complete)
            throw std::runtime_error("V3 wallet coverage return requires a complete wallet");
        const std::string column = LegacyMigrationColumn(db_, "runtime_native_v3_state_v1")
            && NativeV3TransparentState() != WalletManager::NativeV3State::Absent
            ? "runtime_native_v3_state_v1" : "runtime_legacy_transparent_state_v1";
        if (LegacyMigrationColumn(db_, "runtime_ordinary_receipt"))
            LegacyMigrationExec(db_, "UPDATE wallet_meta SET runtime_ordinary_invalid=1,"
                "runtime_ordinary_receipt=NULL WHERE id=1");
        LegacyMigrationStatement write(db_, ("UPDATE wallet_meta SET " + column +
            "='pending' WHERE id=1 AND " + column + "='complete'").c_str());
        if (sqlite3_step(write.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1)
            throw std::runtime_error("V3 wallet coverage return failed");
        LegacyMigrationExec(db_, "COMMIT");
    } catch (...) {
        if (!sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        throw;
    }
}

void WalletManager::PublishRecoveredBlockchainHeight(uint32_t expected_previous,
                                                      uint32_t recovered, uint64_t session) {
    auto lease = AcquireDatabaseLease();
    if (lease->Session() != session ||
        lease->TypedTransparentState() != LegacyTransparentState::Complete)
        throw std::runtime_error("Legacy wallet height publication ownership unavailable");
    if (LegacyMigrationHeight(lease->Database(), "SELECT height FROM tip WHERE rowid=1") != recovered ||
        LegacyMigrationHeight(lease->Database(),
            "SELECT last_scanned_height FROM sync_meta WHERE id=1") != recovered)
        throw std::runtime_error("Legacy wallet durable recovery height mismatch");
    {
        std::lock_guard<std::mutex> lock(height_mu_);
        if (current_blockchain_height_ != expected_previous &&
            current_blockchain_height_ != recovered)
            throw std::runtime_error("Legacy wallet published recovery height changed");
        current_blockchain_height_ = recovered;
    }
    height_cv_.notify_all();
}

WalletManager::RecoverySeed::RecoverySeed(WalletManager& owner, std::span<const uint8_t> seed)
    : owner_(owner), thread_(std::this_thread::get_id()) {
    if (seed.size() != bytes_.size()) throw std::runtime_error("Wallet recovery seed unavailable");
    std::copy(seed.begin(), seed.end(), bytes_.begin());
    ++owner_.recovery_seeds_;
}
WalletManager::RecoverySeed::~RecoverySeed() noexcept {
    OPENSSL_cleanse(bytes_.data(), bytes_.size());
    if (thread_ != std::this_thread::get_id() || owner_.recovery_seeds_ != 1)
        std::terminate();
    --owner_.recovery_seeds_;
}
std::unique_ptr<WalletManager::RecoverySeed>
WalletManager::DatabaseLease::CopyRecoverySeed(uint64_t expected_session) {
    if (thread_ != std::this_thread::get_id() || !db_ || name_.empty() ||
        expected_session != session_ || owner_.database_session_ != session_ || owner_.recovery_seeds_)
        throw std::runtime_error("Wallet recovery key ownership unavailable");
    owner_.checkUnlockTimeout();
    if (owner_.wallet_locked_ || owner_.master_seed_.size() != 64)
        throw std::runtime_error("Wallet recovery seed unavailable");
    return std::unique_ptr<RecoverySeed>(new RecoverySeed(owner_,owner_.master_seed_));
}

std::optional<SigningKey> WalletManager::DatabaseLease::ResolveSigningKey(
    const std::string& script_pubkey,const RecoverySeed& pin) {
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ ||
       &pin.owner_!=&owner_ || !db_ || db_!=owner_.db_ ||
       session_!=owner_.database_session_ || owner_.recovery_seeds_!=1)
        throw std::runtime_error("Signing key owner does not match wallet lease");
    std::vector<uint8_t> script;
    if(!util::unhex(script_pubkey,script) || script.empty())return std::nullopt;
    auto policy=script.size()==34 && script[0]==0x51 && script[1]==0x20
        ?SigningKeyPolicy::TaprootCanonical:SigningKeyPolicy::Untweaked;
    auto key=owner_.deriveKeyForScriptPubKeyOwned(script_pubkey,&policy,true);
    if(!key)return std::nullopt;
    return SigningKey(std::move(*key),std::move(script),policy);
}

std::optional<SigningKey> WalletManager::DatabaseLease::ResolveSigningKeyInTransaction(
    const std::string& script_pubkey,const RecoverySeed& pin,const CheckedHdAddresses* checked) {
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ ||
       &pin.owner_!=&owner_ || !db_ || db_!=owner_.db_ ||
       session_!=owner_.database_session_ || owner_.recovery_seeds_!=1 ||
       sqlite3_get_autocommit(db_))
        throw std::runtime_error("Signing key requires this wallet's active transaction and seed owner");
    std::vector<uint8_t> script;
    if(!util::unhex(script_pubkey,script) || script.empty())return std::nullopt;
    auto policy=script.size()==34 && script[0]==0x51 && script[1]==0x20
        ?SigningKeyPolicy::TaprootCanonical:SigningKeyPolicy::Untweaked;
    auto key=owner_.deriveKeyForScriptPubKeyOwned(script_pubkey,&policy,true,true,checked);
    if(!key)return std::nullopt;
    return SigningKey(std::move(*key),std::move(script),policy);
}

namespace {
constexpr size_t kPaymentBytes=16*1024*1024;
constexpr size_t kPaymentCount=4096;
struct PaymentSecret {
    std::string value;
    ~PaymentSecret(){secureClearString(value);}
};
std::string PaymentKey(std::span<const uint8_t> seed) {
    if(seed.size()!=64)throw std::runtime_error("Pending payment seed unavailable");
    PaymentSecret material{"Dinero wallet pending payment owner v1"};
    material.value.append(reinterpret_cast<const char*>(seed.data()),seed.size());
    std::array<uint8_t,32> key{};
    ::SHA256(reinterpret_cast<const uint8_t*>(material.value.data()),material.value.size(),key.data());
    std::string out(reinterpret_cast<const char*>(key.data()),key.size());
    OPENSSL_cleanse(key.data(),key.size());return out;
}
bool PaymentColumnNamed(sqlite3* db,std::string_view column) {
    IssuedStatement q(db,"PRAGMA table_info(wallet_meta)");bool found=false;size_t rows=0;int rc;
    while((rc=sqlite3_step(q.value.get()))==SQLITE_ROW) {
        if(sqlite3_column_type(q.value.get(),1)!=SQLITE_TEXT)throw std::runtime_error("Payment schema unavailable");
        const auto* p=static_cast<const char*>(sqlite3_column_blob(q.value.get(),1));
        const int n=sqlite3_column_bytes(q.value.get(),1);
        if(!p || n<=0)throw std::runtime_error("Payment schema malformed");
        found|=std::string_view(p,n)==column;++rows;
    }
    IssuanceCheck(db,rc,SQLITE_DONE);
    if(!rows)throw std::runtime_error("Payment wallet metadata missing");
    return found;
}
// Payments a legacy v3 recovery set aside (sealed like the owner column).
bool SetAsidePaymentColumn(sqlite3* db){return PaymentColumnNamed(db,"pending_payment_set_aside");}
bool PaymentColumn(sqlite3* db) {
    IssuedStatement q(db,"PRAGMA table_info(wallet_meta)");bool found=false;size_t rows=0;int rc;
    while((rc=sqlite3_step(q.value.get()))==SQLITE_ROW) {
        if(sqlite3_column_type(q.value.get(),1)!=SQLITE_TEXT)throw std::runtime_error("Payment schema unavailable");
        const auto* p=static_cast<const char*>(sqlite3_column_blob(q.value.get(),1));
        const int n=sqlite3_column_bytes(q.value.get(),1);
        if(!p || n<=0)throw std::runtime_error("Payment schema malformed");
        found|=std::string_view(p,n)=="pending_payment_owner";++rows;
    }
    IssuanceCheck(db,rc,SQLITE_DONE);
    if(!rows)throw std::runtime_error("Payment wallet metadata missing");
    return found;
}
std::string PaymentIdentity(sqlite3* db) {
    IssuedStatement q(db,"SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
    IssuanceCheck(db,sqlite3_step(q.value.get()),SQLITE_ROW);
    const auto* p=static_cast<const char*>(sqlite3_column_blob(q.value.get(),0));
    if(sqlite3_column_type(q.value.get(),0)!=SQLITE_BLOB || sqlite3_column_bytes(q.value.get(),0)!=32 || !p)
        throw std::runtime_error("Payment identity unavailable");
    std::string id(p,32);q.Done();
    if(std::all_of(id.begin(),id.end(),[](char c){return c==0;}))throw std::runtime_error("Payment identity invalid");
    return id;
}
void PaymentU64(std::string& out,uint64_t n) {
    for(int i=0;i<8;++i)out.push_back(char(n>>(8*i)));
}
void PaymentField(std::string& out,std::string_view bytes) {
    if(bytes.size()>kPaymentBytes-8 || out.size()>kPaymentBytes-bytes.size()-8)
        throw std::runtime_error("Pending payment capacity exceeded");
    PaymentU64(out,bytes.size());out.append(bytes);
}
void PaymentBlob(std::string& out,const std::vector<uint8_t>& bytes) {
    PaymentField(out,std::string_view(reinterpret_cast<const char*>(bytes.data()),bytes.size()));
}
struct PaymentReader {
    std::string_view bytes;size_t pos=0;
    uint64_t U64(){
        if(bytes.size()-pos<8)throw std::runtime_error("Payment framing incomplete");
        uint64_t n=0;for(int i=0;i<8;++i)n|=uint64_t(uint8_t(bytes[pos++]))<<(8*i);return n;
    }
    std::string Field(){
        const auto n=U64();if(n>bytes.size()-pos)throw std::runtime_error("Payment field incomplete");
        std::string out(bytes.substr(pos,size_t(n)));pos+=size_t(n);return out;
    }
    std::vector<uint8_t> Blob(){const auto s=Field();return {s.begin(),s.end()};}
};
uint64_t PaymentSum(uint64_t sum,uint64_t n) {
    if(n>MAX_SUPPLY_UNA_CONST || sum>MAX_SUPPLY_UNA_CONST-n)
        throw std::runtime_error("Payment amount range invalid");
    return sum+n;
}
std::vector<uint8_t> PaymentScript(const std::string& address) {
    // Use the shared address codec already linked by the wallet library.
    // Preserve the recorded network prefix; this is not network selection.
    for(const auto* hrp:{"din","tdin","rdin"}) {
        const auto parsed=DecodeWitnessAddress(address,hrp);
        if(parsed.is_valid && parsed.is_witness && !parsed.script_pubkey.empty())return parsed.script_pubkey;
    }
    throw std::runtime_error("Pending payment requires a valid witness address");
}
std::vector<PendingPaymentRecipient> PaymentRecipients(const PendingPaymentIntent& intent) {
    if (intent.additional_recipients.size() >= kPaymentCount)
        throw std::runtime_error("Payment recipient capacity exceeded");
    std::vector<PendingPaymentRecipient> result{{intent.address, intent.amount_una}};
    result.insert(result.end(), intent.additional_recipients.begin(), intent.additional_recipients.end());
    for (const auto& recipient : result) {
        if (recipient.address.empty() || recipient.address.find('\0') != std::string::npos || !recipient.amount_una)
            throw std::runtime_error("Payment recipient invalid");
    }
    return result;
}
uint64_t PaymentIntentTotal(const PendingPaymentIntent& intent) {
    uint64_t total = 0;
    for (const auto& recipient : PaymentRecipients(intent)) total = PaymentSum(total, recipient.amount_una);
    return total;
}
void ValidatePaymentRequest(const PendingPaymentIntent& intent) {
    if (!intent.request) throw std::runtime_error("Explicit payment request required");
    const auto& request = *intent.request;
    const auto nonzero = [](const auto& bytes) {
        return std::any_of(bytes.begin(), bytes.end(), [](uint8_t b) { return b != 0; });
    };
    if ((request.domain != PendingPaymentRequestDomain::VaultWithdrawal &&
         request.domain != PendingPaymentRequestDomain::PoolPayout &&
         request.domain != PendingPaymentRequestDomain::SwapFunding) ||
        !nonzero(request.owner) || !nonzero(request.id) ||
        request.fee_rate_hint > MAX_SUPPLY_UNA_CONST ||
        request.maximum_fee_una > MAX_SUPPLY_UNA_CONST ||
        request.audit_context.size() > 4096 || request.audit_context.find('\0') != std::string::npos ||
        intent.label.find('\0') != std::string::npos)
        throw std::runtime_error("Payment request binding invalid");
    if (request.domain == PendingPaymentRequestDomain::SwapFunding &&
        (!intent.additional_recipients.empty() || !request.maximum_fee_una))
        throw std::runtime_error("Swap funding requires one recipient and an explicit fee ceiling");
    if (request.pool_origins.size()>256 ||
        (!request.pool_origins.empty() && request.domain!=PendingPaymentRequestDomain::PoolPayout))
        throw std::runtime_error("Pool allocation reference domain or capacity invalid");
    for(size_t i=0;i<request.pool_origins.size();++i) {
        if(!nonzero(request.pool_origins[i]) ||
           (i && !(request.pool_origins[i-1]<request.pool_origins[i])))
            throw std::runtime_error("Pool allocation references must be nonzero, sorted and unique");
    }
    for (const auto& recipient : PaymentRecipients(intent)) (void)PaymentScript(recipient.address);
    (void)PaymentIntentTotal(intent);
}
std::string PaymentRequestIdentity(const PendingPaymentRequest& request) {
    std::string out;
    PaymentU64(out, static_cast<uint64_t>(request.domain));
    out.append(reinterpret_cast<const char*>(request.owner.data()), request.owner.size());
    out.append(reinterpret_cast<const char*>(request.id.data()), request.id.size());
    return out;
}
std::optional<PendingPayment> FindPaymentRequestInRecords(
    const std::vector<PendingPayment>& records, const PendingPaymentIntent& intent) {
    ValidatePaymentRequest(intent);
    std::optional<PendingPayment> found;
    const auto identity = PaymentRequestIdentity(*intent.request);
    for (const auto& record : records) {
        if (!record.intent.request) continue;
        const auto& prior=*record.intent.request;
        const bool same=PaymentRequestIdentity(prior)==identity;
        if(intent.request->domain==PendingPaymentRequestDomain::PoolPayout &&
           prior.domain==PendingPaymentRequestDomain::PoolPayout) {
            // Both vectors are canonical. A new request ID, owner or batch
            // cannot turn an already-retained allocation into a new payment.
            const auto& incoming=intent.request->pool_origins;
            const auto& existing=prior.pool_origins;
            size_t i=0,j=0;bool overlap=false;
            while(i<incoming.size() && j<existing.size()) {
                if(incoming[i]==existing[j]) {overlap=true;break;}
                if(incoming[i]<existing[j])++i;else ++j;
            }
            if(overlap && (!same || record.intent!=intent))
                throw std::runtime_error("Pool allocation already belongs to a retained payment");
        }
        if(!same)continue;
        if (found || record.intent != intent)
            throw std::runtime_error("Retained payment request conflicts with supplied intent");
        found = record;
    }
    return found;
}
void ValidatePayment(const PendingPayment& p) {
    Transaction tx;size_t consumed=0;
    if(p.signed_body.empty() || p.signed_body.size()>kPaymentBytes ||
       !TransactionSerializer::Deserialize(tx,p.signed_body,consumed) || consumed!=p.signed_body.size() ||
       tx.Serialize(TxSerializationMode::WithWitness)!=p.signed_body ||
       tx.GetTxid().AsUint256().GetHex()!=p.txid || p.inputs.empty() || p.inputs.size()!=tx.vin.size() ||
       p.inputs.size()>kPaymentCount || p.created_at<=0 || p.intent.amount_una==0 ||
       p.intent.address.empty() || p.intent.address.find('\0')!=std::string::npos || p.intent.label.find('\0')!=std::string::npos)
        throw std::runtime_error("Pending payment body invalid");
    std::multiset<std::pair<std::vector<uint8_t>, uint64_t>> required;
    for (const auto& recipient : PaymentRecipients(p.intent))
        required.emplace(PaymentScript(recipient.address), recipient.amount_una);
    std::set<std::string> seen;uint64_t input=0,output=0;
    for(size_t i=0;i<p.inputs.size();++i) {
        const auto& coin=p.inputs[i];const auto& in=tx.vin[i];
        if(coin.txid!=in.prevout.txid.AsUint256().GetHex() || coin.vout!=in.prevout.vout || coin.script.empty() ||
           in.witness.empty() || !seen.insert(coin.txid+":"+std::to_string(coin.vout)).second)
            throw std::runtime_error("Payment input binding invalid");
        input=PaymentSum(input,coin.amount_una);
    }
    for(const auto& out:tx.vout) {
        if(out.is_confidential)throw std::runtime_error("Confidential payment owner unsupported");
        output=PaymentSum(output,out.value.GetUna());
        auto match = required.find({out.scriptPubKey, out.value.GetUna()});
        if (match != required.end()) required.erase(match);
    }
    if(!required.empty() || input<output || input-output!=p.fee_una)
        throw std::runtime_error("Payment intent or fee mismatch");
    (void)PaymentSum(PaymentIntentTotal(p.intent),p.fee_una);
    if (p.intent.request) {
        ValidatePaymentRequest(p.intent);
        if (p.fee_una > p.intent.request->maximum_fee_una)
            throw std::runtime_error("Payment exceeds explicit request fee limit");
    }
}
std::string EncodePayments(const std::string& identity,const std::vector<PendingPayment>& records) {
    if(records.empty() || records.size()>kPaymentCount)throw std::runtime_error("Payment count invalid");
    const bool batch = std::any_of(records.begin(), records.end(), [](const auto& p) {
        return !p.intent.additional_recipients.empty();
    });
    const bool requests = std::any_of(records.begin(), records.end(), [](const auto& p) {
        return p.intent.request.has_value();
    });
    const bool origins=std::any_of(records.begin(),records.end(),[](const auto& p) {
        return p.intent.request && !p.intent.request->pool_origins.empty();
    });
    std::string out=origins?"DNPP04":(requests?"DNPP03":(batch?"DNPP02":"DNPP01"));PaymentField(out,identity);PaymentU64(out,records.size());
    std::set<std::string> txids,reservations,request_ids;
    std::set<std::array<uint8_t,32>> retained_origins;
    for(const auto& p:records) {
        ValidatePayment(p);
        if(!txids.insert(p.txid).second)throw std::runtime_error("Duplicate payment body");
        PaymentField(out,p.txid);PaymentBlob(out,p.signed_body);PaymentField(out,p.intent.address);
        PaymentU64(out,p.intent.amount_una);PaymentField(out,p.intent.label);
        if (batch || requests) {
            PaymentU64(out, p.intent.additional_recipients.size());
            for (const auto& recipient : p.intent.additional_recipients) {
                PaymentField(out, recipient.address);PaymentU64(out, recipient.amount_una);
            }
        }
        if (requests) {
            PaymentU64(out, p.intent.request ? 1 : 0);
            if (p.intent.request) {
                const auto& request = *p.intent.request;
                if (!request_ids.insert(PaymentRequestIdentity(request)).second)
                    throw std::runtime_error("Payment request already retained");
                PaymentU64(out, static_cast<uint64_t>(request.domain));
                PaymentField(out, std::string_view(reinterpret_cast<const char*>(request.owner.data()), request.owner.size()));
                PaymentField(out, std::string_view(reinterpret_cast<const char*>(request.id.data()), request.id.size()));
                PaymentU64(out, request.fee_rate_hint);PaymentU64(out, request.maximum_fee_una);
                PaymentField(out, request.audit_context);
                if(origins) {
                    PaymentU64(out,request.pool_origins.size());
                    for(const auto& origin:request.pool_origins) {
                        if(!retained_origins.insert(origin).second)
                            throw std::runtime_error("Pool allocation retained more than once");
                        PaymentField(out,std::string_view(reinterpret_cast<const char*>(origin.data()),origin.size()));
                    }
                }
            }
        }
        PaymentU64(out,p.fee_una);
        PaymentU64(out,uint64_t(p.created_at));PaymentU64(out,p.inputs.size());
        for(const auto& in:p.inputs) {
            if(!reservations.insert(in.txid+":"+std::to_string(in.vout)).second)
                throw std::runtime_error("Payment input already reserved");
            PaymentField(out,in.txid);PaymentU64(out,in.vout);PaymentU64(out,in.amount_una);PaymentBlob(out,in.script);
        }
        if(out.size()>kPaymentBytes)throw std::runtime_error("Pending payment capacity exceeded");
    }
    return out;
}
// The sealed "no retained payments" value: once installed the owner column
// always holds an authenticated value, also after a recovery released every
// payment.
std::string EmptyPayments(const std::string& identity) {
    std::string out="DNPP00";PaymentField(out,identity);return out;
}
std::vector<PendingPayment> DecodePayments(const std::string& plain,const std::string& identity) {
    if(plain.substr(0,6)=="DNPP00") {
        if(plain!=EmptyPayments(identity))throw std::runtime_error("Payment format invalid");
        return {};
    }
    const bool origins = plain.substr(0,6)=="DNPP04";
    const bool requests = origins || plain.substr(0,6)=="DNPP03";
    const bool batch = requests || plain.substr(0,6)=="DNPP02";
    if(plain.size()>kPaymentBytes || (!batch && plain.substr(0,6)!="DNPP01"))throw std::runtime_error("Payment format invalid");
    PaymentReader r{std::string_view(plain).substr(6)};
    if(r.Field()!=identity)throw std::runtime_error("Payment belongs to another wallet");
    const auto n=r.U64();if(!n || n>kPaymentCount)throw std::runtime_error("Payment count invalid");
    std::vector<PendingPayment> result;
    for(uint64_t i=0;i<n;++i) {
        PendingPayment p;p.txid=r.Field();p.signed_body=r.Blob();p.intent.address=r.Field();
        p.intent.amount_una=r.U64();p.intent.label=r.Field();
        if (batch) {
            const auto count = r.U64();
            if (count >= kPaymentCount) throw std::runtime_error("Payment recipient capacity exceeded");
            for (uint64_t j = 0; j < count; ++j) p.intent.additional_recipients.push_back({r.Field(), r.U64()});
        }
        if (requests) {
            const auto present = r.U64();
            if (present > 1) throw std::runtime_error("Payment request flag invalid");
            if (present) {
                PendingPaymentRequest request;
                request.domain = static_cast<PendingPaymentRequestDomain>(r.U64());
                const auto owner = r.Field(), id = r.Field();
                if (owner.size() != request.owner.size() || id.size() != request.id.size())
                    throw std::runtime_error("Payment request identity framing invalid");
                std::copy(owner.begin(), owner.end(), request.owner.begin());
                std::copy(id.begin(), id.end(), request.id.begin());
                request.fee_rate_hint = r.U64();request.maximum_fee_una = r.U64();
                request.audit_context = r.Field();
                if(origins) {
                    const auto count=r.U64();
                    if(count>256)throw std::runtime_error("Pool allocation reference capacity exceeded");
                    for(uint64_t j=0;j<count;++j) {
                        const auto bytes=r.Field();std::array<uint8_t,32> origin{};
                        if(bytes.size()!=origin.size())throw std::runtime_error("Pool allocation reference framing invalid");
                        std::copy(bytes.begin(),bytes.end(),origin.begin());request.pool_origins.push_back(origin);
                    }
                }
                p.intent.request = std::move(request);
            }
        }
        p.fee_una=r.U64();
        auto time=r.U64();if(time>INT64_MAX)throw std::runtime_error("Payment time invalid");p.created_at=int64_t(time);
        const auto count=r.U64();if(!count || count>kPaymentCount)throw std::runtime_error("Payment inputs invalid");
        for(uint64_t j=0;j<count;++j) {
            PendingPaymentInput in;in.txid=r.Field();const auto index=r.U64();
            if(index>UINT32_MAX)throw std::runtime_error("Payment output index invalid");in.vout=uint32_t(index);
            in.amount_una=r.U64();in.script=r.Blob();p.inputs.push_back(std::move(in));
        }
        result.push_back(std::move(p));
    }
    if(r.pos!=r.bytes.size())throw std::runtime_error("Trailing payment data");
    PaymentSecret canonical{EncodePayments(identity,result)};
    if(canonical.value!=plain)throw std::runtime_error("Noncanonical payment owner");
    return result;
}
} // namespace

std::vector<PendingPayment> WalletManager::ReadPendingPaymentsOwned(std::span<const uint8_t> seed) const {
    if(!db_ || sqlite3_get_autocommit(db_))throw std::logic_error("Payment read requires owned transaction");
    if(!PaymentColumn(db_))return {};
    IssuedStatement q(db_,"SELECT pending_payment_owner FROM wallet_meta WHERE id=1");
    IssuanceCheck(db_,sqlite3_step(q.value.get()),SQLITE_ROW);
    const auto* bytes=static_cast<const char*>(sqlite3_column_blob(q.value.get(),0));
    const int size=sqlite3_column_bytes(q.value.get(),0);
    if(sqlite3_column_type(q.value.get(),0)!=SQLITE_BLOB || !bytes || size<28 || size>int(kPaymentBytes+28))
        throw std::runtime_error("Pending payment owner missing or malformed");
    const std::string sealed(bytes,size);q.Done();
    PaymentSecret key{PaymentKey(seed)},plain{decryptData(sealed,key.value)};
    auto records=DecodePayments(plain.value,PaymentIdentity(db_));
    for(const auto& p:records) {
        IssuedStatement history(db_,"SELECT address,amount,category,label,time FROM transactions WHERE wallet_id=? AND txid=?");
        history.Int(1,current_wallet_id_);history.Text(2,p.txid);
        IssuanceCheck(db_,sqlite3_step(history.value.get()),SQLITE_ROW);
        const auto text=[&](int col,const std::string& expected) {
            const auto* bytes=static_cast<const char*>(sqlite3_column_blob(history.value.get(),col));
            const int n=sqlite3_column_bytes(history.value.get(),col);
            return sqlite3_column_type(history.value.get(),col)==SQLITE_TEXT && n==int(expected.size()) &&
                (n==0 || (bytes && std::memcmp(bytes,expected.data(),size_t(n))==0));
        };
        if(!text(0,p.intent.address) || !text(2,"send") || !text(3,p.intent.label) ||
           sqlite3_column_type(history.value.get(),1)!=SQLITE_FLOAT ||
           sqlite3_column_double(history.value.get(),1)!=-static_cast<double>(PaymentSum(PaymentIntentTotal(p.intent),p.fee_una))/1e8 ||
           sqlite3_column_type(history.value.get(),4)!=SQLITE_INTEGER || sqlite3_column_int64(history.value.get(),4)!=p.created_at)
            throw std::runtime_error("Pending payment history differs from retained intent");
        history.Done();
    }
    return records;
}

std::vector<PendingPayment> WalletManager::ReadSetAsidePaymentsOwned(std::span<const uint8_t> seed) const {
    if(!db_ || sqlite3_get_autocommit(db_))throw std::logic_error("Payment read requires owned transaction");
    if(!SetAsidePaymentColumn(db_))return {};
    IssuedStatement q(db_,"SELECT pending_payment_set_aside FROM wallet_meta WHERE id=1");
    IssuanceCheck(db_,sqlite3_step(q.value.get()),SQLITE_ROW);
    if(sqlite3_column_type(q.value.get(),0)==SQLITE_NULL)return {};
    const auto* bytes=static_cast<const char*>(sqlite3_column_blob(q.value.get(),0));
    const int size=sqlite3_column_bytes(q.value.get(),0);
    if(sqlite3_column_type(q.value.get(),0)!=SQLITE_BLOB || !bytes || size<28 || size>int(kPaymentBytes+28))
        throw std::runtime_error("Set-aside payments malformed");
    const std::string sealed(bytes,size);q.Done();
    PaymentSecret key{PaymentKey(seed)},plain{decryptData(sealed,key.value)};
    // No history cross-check: a set-aside payment's history row may be gone.
    return DecodePayments(plain.value,PaymentIdentity(db_));
}

std::vector<PendingPayment> WalletManager::DatabaseLease::SetAsidePendingPaymentsInTransaction(
    const RecoverySeed& pin,const std::set<std::string>& txids) {
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ || &pin.owner_!=&owner_ ||
       !db_ || db_!=owner_.db_ || session_!=owner_.database_session_ || owner_.recovery_seeds_!=1 ||
       sqlite3_get_autocommit(db_))
        throw std::runtime_error("Payment set-aside requires the caller's active wallet owner");
    if(txids.empty())return {};
    auto records=owner_.ReadPendingPaymentsOwned(pin.Bytes());
    std::vector<PendingPayment> kept,removed;
    for(auto& p:records)(txids.contains(p.txid)?removed:kept).push_back(std::move(p));
    if(removed.size()!=txids.size())throw std::runtime_error("Payment set-aside names an unknown payment");
    auto aside=owner_.ReadSetAsidePaymentsOwned(pin.Bytes());
    aside.insert(aside.end(),removed.begin(),removed.end());
    const auto identity=PaymentIdentity(db_);
    PaymentSecret key{PaymentKey(pin.Bytes())};
    PaymentSecret owner_plain{kept.empty()?EmptyPayments(identity):EncodePayments(identity,kept)};
    PaymentSecret aside_plain{EncodePayments(identity,aside)};
    const auto owner_sealed=owner_.encryptData(owner_plain.value,key.value);
    const auto aside_sealed=owner_.encryptData(aside_plain.value,key.value);
    if(!SetAsidePaymentColumn(db_))
        IssuanceCheck(db_,sqlite3_exec(db_,"ALTER TABLE wallet_meta ADD COLUMN pending_payment_set_aside BLOB",nullptr,nullptr,nullptr),SQLITE_OK);
    IssuedStatement save(db_,"UPDATE wallet_meta SET pending_payment_owner=?,pending_payment_set_aside=? WHERE id=1");
    save.Blob(1,owner_sealed.data(),int(owner_sealed.size()));save.Blob(2,aside_sealed.data(),int(aside_sealed.size()));
    save.Done(true);
    return removed;
}

std::string WalletManager::DatabaseLease::PublicRowsReceipt() const {
    if(!db_ || !NativeOrdinaryReceiptSealed(db_))return {};
    IssuedStatement q(db_,"SELECT runtime_ordinary_receipt FROM wallet_meta WHERE id=1");
    IssuanceCheck(db_,sqlite3_step(q.value.get()),SQLITE_ROW);
    const auto* bytes=static_cast<const char*>(sqlite3_column_blob(q.value.get(),0));
    const int size=sqlite3_column_bytes(q.value.get(),0);
    std::string receipt=bytes&&size>0?std::string(bytes,size_t(size)):std::string();q.Done();
    return receipt;
}

size_t WalletManager::DatabaseLease::ReleaseFinishedPayments(
    const RecoverySeed& pin,const std::set<std::string>& lost,std::vector<uint256>* dead_ids) {
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ || &pin.owner_!=&owner_ ||
       !db_ || db_!=owner_.db_ || session_!=owner_.database_session_ || owner_.recovery_seeds_!=1)
        throw std::runtime_error("Payment release owner does not match wallet lease");
    // A change of the chain of this many blocks stops the node for its owner.
    constexpr int64_t kDepth=100;
    IssuedAddressTransaction transaction(db_);
    if(!PaymentColumn(db_) || !NativeOrdinaryReceiptSealed(db_))return 0;
    auto records=owner_.ReadPendingPaymentsOwned(pin.Bytes());
    if(records.empty())return 0;
    IssuedStatement tip(db_,"SELECT height FROM tip WHERE rowid=1");
    IssuanceCheck(db_,sqlite3_step(tip.value.get()),SQLITE_ROW);
    const auto height=sqlite3_column_int64(tip.value.get(),0);tip.Done();
    const auto deep=[&](int64_t block){return block>0 && height-block+1>=kDepth;};
    const auto mined_at=[&](const PendingPayment& p) {
        IssuedStatement q(db_,"SELECT height FROM transactions WHERE wallet_id=? AND txid=?");
        q.Int(1,owner_.current_wallet_id_);q.Text(2,p.txid);
        IssuanceCheck(db_,sqlite3_step(q.value.get()),SQLITE_ROW);
        const auto block=sqlite3_column_int64(q.value.get(),0);q.Done();return block;
    };
    // Payments that no block can take any more. What they would have paid back
    // does not exist either, so a payment that uses it is dead as well.
    // The private side lets go of an old-format payment sooner than kDepth
    // after the switch. Its findings count here once the switch is that deep.
    const bool findings=consensus::DineroShieldedHeight(Params())==consensus::kDineroUnscheduled ||
        (height>=kDepth && consensus::DineroShieldedActive(consensus::ShieldedNetworkCode(Params()),uint32_t(height-kDepth+1)));
    auto gone=ExpiredTransactions(db_,findings);std::set<std::string> dead;
    // Since Orchard a transaction above this size makes its block invalid.
    const bool size_limit=height>=kDepth && consensus::OrchardActiveForHeight(Params(),uint32_t(height-kDepth+1));
    const auto too_large=[&](const PendingPayment& p){return size_limit && p.signed_body.size()>consensus::MAX_TX_SIZE;};
    const auto without=[&](const PendingPayment& p,const PendingPaymentInput& in) {
        IssuedStatement q(db_,"SELECT is_spent,COALESCE(spent_txid,''),COALESCE(spent_height,0) FROM utxos WHERE wallet_id=? AND txid=? AND vout=?");
        q.Int(1,owner_.current_wallet_id_);q.Text(2,in.txid);q.Int(3,in.vout);
        const int rc=sqlite3_step(q.value.get());
        // Not being there proves nothing by itself: the block that has the
        // coin may still be read, or its transaction may be mined again.
        if(rc==SQLITE_DONE)return lost.contains(in.txid) || gone.contains(in.txid);
        IssuanceCheck(db_,rc,SQLITE_ROW);
        const auto* by=reinterpret_cast<const char*>(sqlite3_column_text(q.value.get(),1));
        const std::string spender(by?by:"");
        const bool other=sqlite3_column_int64(q.value.get(),0)==1 && !spender.empty() && spender!=p.txid &&
            deep(sqlite3_column_int64(q.value.get(),2));
        q.Done();return other;
    };
    for(bool again=true;again;) {
        again=false;
        for(const auto& p:records)
            if(!gone.contains(p.txid) && mined_at(p)<=0 && (too_large(p) ||
               std::any_of(p.inputs.begin(),p.inputs.end(),[&](const auto& in){return without(p,in);}))) {
                gone.insert(p.txid);dead.insert(p.txid);again=true;
            }
    }
    std::vector<PendingPayment> kept;std::vector<std::string> expired;const auto before=records.size();
    for(auto& p:records) {
        if(p.intent.request || !(dead.contains(p.txid) || deep(mined_at(p))))kept.push_back(std::move(p));
        else if(dead.contains(p.txid))expired.push_back(p.txid);
    }
    if(kept.size()==before)return 0;
    const auto identity=PaymentIdentity(db_);
    PaymentSecret plain{kept.empty()?EmptyPayments(identity):EncodePayments(identity,kept)},key{PaymentKey(pin.Bytes())};
    const auto sealed=owner_.encryptData(plain.value,key.value);
    IssuedStatement save(db_,"UPDATE wallet_meta SET pending_payment_owner=? WHERE id=1");
    save.Blob(1,sealed.data(),int(sealed.size()));save.Done(true);
    if(!expired.empty())IssuanceCheck(db_,sqlite3_exec(db_,kExpiredPaymentTable,nullptr,nullptr,nullptr),SQLITE_OK);
    for(const auto& txid:expired) {
        std::vector<uint8_t> id;
        if(!util::unhex(txid,id) || id.size()!=32)throw std::runtime_error("Finished payment identity malformed");
        IssuedStatement row(db_,"INSERT OR IGNORE INTO orchard_expired_v1(operation_id,account,shield,txid) VALUES(?,-1,0,?)");
        row.Blob(1,id.data(),int(id.size()));row.Text(2,txid);row.Done();
    }
    transaction.Commit();
    if(dead_ids)for(const auto& txid:expired)dead_ids->push_back(uint256::FromHexUnsafe(txid));
    return before-kept.size();
}

std::optional<std::string> WalletManager::DatabaseLease::RecoverySetAsideNotice() const {
    if(!db_ || !PaymentColumnNamed(db_,"recovery_set_aside_notice"))return std::nullopt;
    IssuedStatement q(db_,"SELECT recovery_set_aside_notice FROM wallet_meta WHERE id=1");
    IssuanceCheck(db_,sqlite3_step(q.value.get()),SQLITE_ROW);
    if(sqlite3_column_type(q.value.get(),0)!=SQLITE_TEXT)return std::nullopt;
    const auto* text=static_cast<const char*>(sqlite3_column_blob(q.value.get(),0));
    const int n=sqlite3_column_bytes(q.value.get(),0);
    std::string value=text&&n>0?std::string(text,size_t(n)):std::string();q.Done();
    if(value.empty())return std::nullopt;
    return value;
}

std::vector<PendingPayment> WalletManager::getPendingPayments() const {
    auto& self=const_cast<WalletManager&>(*this);auto lease=self.AcquireDatabaseLease();
    if(!db_)throw std::runtime_error("Wallet not loaded");
    IssuedAddressTransaction transaction(db_);
    if(!PaymentColumn(db_)){transaction.Commit();return {};}
    auto pin=lease->CopyRecoverySeed(lease->Session());
    auto records=ReadPendingPaymentsOwned(pin->Bytes());transaction.Commit();return records;
}

std::vector<PendingPayment> WalletManager::DatabaseLease::ReadPendingPaymentsInTransaction(
    const RecoverySeed& pin) {
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ || &pin.owner_!=&owner_ ||
       !db_ || db_!=owner_.db_ || session_!=owner_.database_session_ || owner_.recovery_seeds_!=1 ||
       sqlite3_get_autocommit(db_))
        throw std::runtime_error("Payment inventory requires the caller's active wallet owner");
    return owner_.ReadPendingPaymentsOwned(pin.Bytes());
}

std::map<std::vector<uint8_t>,std::string>
WalletManager::DatabaseLease::ReadHistoricalImportScriptsInTransaction(const RecoverySeed* pin) {
    if(thread_!=std::this_thread::get_id() || !db_ || db_!=owner_.db_ ||
       session_!=owner_.database_session_ || sqlite3_get_autocommit(db_))
        throw std::runtime_error("Historical inventory requires this wallet's active transaction");
    if(pin && (pin->thread_!=thread_ || &pin->owner_!=&owner_ || owner_.recovery_seeds_!=1))
        throw std::runtime_error("Historical inventory seed owner mismatch");
    IssuedStatement rows(db_,"SELECT address FROM imported_keys ORDER BY address");
    std::map<std::vector<uint8_t>,std::string> result;
    std::unique_ptr<RecoverySeed> local_pin;
    size_t count=0;int rc;
    while((rc=sqlite3_step(rows.value.get()))==SQLITE_ROW) {
        if(++count>65536)throw std::runtime_error("Historical inventory capacity exceeded");
        auto* q=rows.value.get();const auto* bytes=static_cast<const char*>(sqlite3_column_blob(q,0));
        const int size=sqlite3_column_bytes(q,0);
        if(sqlite3_column_type(q,0)!=SQLITE_TEXT || !bytes || size<=0 || size>128 || std::memchr(bytes,0,size))
            throw std::runtime_error("Historical inventory address malformed");
        const std::string address(bytes,size);
        const auto decoded=AddressCodec::decode(address);
        if(decoded.type!=::AddrType::P2TR || decoded.network!=Network::MAIN || decoded.data.size()!=32 ||
           AddressCodec::encodeP2TR(Network::MAIN,decoded.data)!=address)
            throw std::runtime_error("Historical inventory recorded address is not exact MAIN Taproot");
        std::vector<uint8_t> script{0x51,0x20};script.insert(script.end(),decoded.data.begin(),decoded.data.end());
        if(!pin){local_pin=CopyRecoverySeed(session_);pin=local_pin.get();}
        // The actual typed resolver authenticates explicit-length raw32/hex64
        // ciphertext and the predecessor SHA256(xonly || 0x00) tweak. Its
        // scoped SigningKey cleanses the scalar; only public ownership escapes.
        const auto key=ResolveSigningKeyInTransaction(util::hex(script),*pin);
        if(!key || key->policy!=SigningKeyPolicy::TaprootHistoricalImport || key->script!=script ||
           !result.emplace(std::move(script),address).second)
            throw std::runtime_error("Historical inventory signing owner unavailable or ambiguous");
    }
    IssuanceCheck(db_,rc,SQLITE_DONE);
    return result;
}

void WalletManager::DatabaseLease::BeginP2MRIssuance(
    const RecoverySeed& pin,const std::string& path,uint32_t leaf) {
    if(thread_!=std::this_thread::get_id() || &pin.owner_!=&owner_ ||
       pin.thread_!=thread_ || session_!=owner_.database_session_ ||
       owner_.db_!=db_ || owner_.recovery_seeds_!=1 || path.empty() ||
       path.size()>128 || path.find('\0')!=std::string::npos ||
       !path.starts_with("m/88'/1448'/"))
        throw std::runtime_error("P2MR issuance owner unavailable");
    // Before any typed v3 enrollment the script domain is free. After native
    // enrollment began, only an index an open P2MR target owes may be issued
    // (the Pending wallet's coverage waits for it); never in Complete.
    if(TypedTransparentState()!=WalletManager::LegacyTransparentState::Absent) {
        const auto idx=NativeP2MRPoolIndex(path,leaf);
        if(LegacyTransparentState()!=WalletManager::LegacyTransparentState::Absent ||
           NativeV3TransparentState()!=WalletManager::NativeV3State::Pending ||
           !idx || !NativeP2MRTargetOwing(db_,*idx))
            throw std::runtime_error("P2MR issuance owner unavailable");
    }
    IssuedAddressTransaction transaction(db_);
    ValidateRecoveryInventoryInTransaction(pin);
    IssuanceCheck(db_,sqlite3_exec(db_,
        "CREATE TABLE IF NOT EXISTS p2mr_issuance_intent_v1("
        "id INTEGER PRIMARY KEY CHECK(id=1),path TEXT NOT NULL,leaf_index INTEGER NOT NULL)",
        nullptr,nullptr,nullptr),SQLITE_OK);
    IssuedStatement existing(db_,"SELECT path,leaf_index FROM p2mr_issuance_intent_v1 WHERE id=1");
    const int found=sqlite3_step(existing.value.get());
    if(found==SQLITE_ROW) {
        const auto* bytes=static_cast<const char*>(sqlite3_column_blob(existing.value.get(),0));
        const int n=sqlite3_column_bytes(existing.value.get(),0);
        if(sqlite3_column_type(existing.value.get(),0)!=SQLITE_TEXT || !bytes ||
           n!=int(path.size()) || std::memcmp(bytes,path.data(),n)!=0 ||
           sqlite3_column_type(existing.value.get(),1)!=SQLITE_INTEGER ||
           sqlite3_column_int64(existing.value.get(),1)!=leaf)
            throw std::runtime_error("Another P2MR issuance intent needs recovery");
        existing.Done();
    } else {
        IssuanceCheck(db_,found,SQLITE_DONE);
        existing.value.reset();
        IssuedStatement add(db_,"INSERT INTO p2mr_issuance_intent_v1(id,path,leaf_index) VALUES(1,?,?)");
        add.Text(1,path);add.Int(2,leaf);add.Done(true);
    }
    transaction.Commit();
}

void WalletManager::DatabaseLease::CompleteP2MRIssuance(
    const RecoverySeed& pin,const std::string& path,uint32_t leaf,
    const std::vector<uint8_t>& script) {
    if(thread_!=std::this_thread::get_id() || &pin.owner_!=&owner_ ||
       pin.thread_!=thread_ || session_!=owner_.database_session_ ||
       owner_.db_!=db_ || owner_.recovery_seeds_!=1 ||
       script.size()!=34 || script[0]!=0x53 || script[1]!=0x20)
        throw std::runtime_error("P2MR issuance completion owner unavailable");
    IssuedAddressTransaction transaction(db_);
    std::map<std::vector<uint8_t>,std::string> authenticated_pq_scripts;
    ValidateRecoveryInventoryInTransaction(pin,&authenticated_pq_scripts);
    IssuedStatement intent(db_,"SELECT 1 FROM p2mr_issuance_intent_v1 WHERE id=1");
    IssuanceCheck(db_,sqlite3_step(intent.value.get()),SQLITE_DONE);
    IssuedStatement watched(db_,"SELECT path,is_change FROM watch_scripts WHERE script_pubkey=?");
    watched.Blob(1,script.data(),int(script.size()));
    IssuanceCheck(db_,sqlite3_step(watched.value.get()),SQLITE_ROW);
    const auto* bytes=static_cast<const char*>(sqlite3_column_blob(watched.value.get(),0));
    const int n=sqlite3_column_bytes(watched.value.get(),0);
    if(sqlite3_column_type(watched.value.get(),0)!=SQLITE_TEXT || !bytes ||
       n!=int(path.size()) || std::memcmp(bytes,path.data(),n)!=0 ||
       sqlite3_column_type(watched.value.get(),1)!=SQLITE_INTEGER ||
       sqlite3_column_int64(watched.value.get(),1)!=0)
        throw std::runtime_error("P2MR issuance completion watch owner mismatch");
    watched.Done();
    std::array<uint8_t,32> root{};
    std::copy_n(script.data()+2,32,root.begin());
    wallet::V7P2MRStore store;
    if(store.OpenExistingReadOnly(owner_.GetV7P2MRStorePath())!=wallet::V7P2MRStore::OpenResult::Ok)
        throw std::runtime_error("P2MR issuance key store unavailable");
    const auto recorded=store.GetByMerkleRoot(owner_.current_wallet_id_,root);
    if(!recorded || recorded->derivation_path!=path || recorded->leaf_index!=leaf)
        throw std::runtime_error("P2MR issuance key identity differs from request");
    transaction.Commit();
    if(owner_.utxo_index_&&!authenticated_pq_scripts.empty())
        owner_.utxo_index_->MergeRegisteredAddresses(authenticated_pq_scripts);
}

void WalletManager::DatabaseLease::AuthenticateP2MRInventory(const RecoverySeed& pin) {
    IssuedAddressTransaction transaction(db_);
    std::map<std::vector<uint8_t>,std::string> authenticated_pq_scripts;
    ValidateRecoveryInventoryInTransaction(pin,&authenticated_pq_scripts);
    transaction.Commit();
    // A repaired watch row is not usable until the live index knows it. The
    // full authenticated set is replayed, so a failed index publication can
    // be retried even after the wallet transaction cleared the intent.
    if(owner_.utxo_index_&&!authenticated_pq_scripts.empty())
        owner_.utxo_index_->MergeRegisteredAddresses(authenticated_pq_scripts);
}

namespace {
// Watch path of a tracked covenant: names its stored descriptor, not a key.
constexpr std::string_view kCovenantWatchPath="m/covenant/1/";
bool IsTrackedCovenant(sqlite3* db,const std::vector<uint8_t>& script,const std::string& path) {
    if(!path.starts_with(kCovenantWatchPath))return false;
    IssuedStatement known(db,"SELECT 1 FROM covenant_descriptors WHERE descriptor_id=? AND script_pubkey=?");
    known.Text(1,path.substr(kCovenantWatchPath.size()));known.Blob(2,script.data(),int(script.size()));
    const int rc=sqlite3_step(known.value.get());
    if(rc==SQLITE_DONE)return false;
    IssuanceCheck(db,rc,SQLITE_ROW);known.Done();
    return true;
}
} // namespace

void WalletManager::DatabaseLease::ValidateRecoveryInventoryInTransaction(
    const RecoverySeed& pin,
    std::map<std::vector<uint8_t>,std::string>* authenticated_pq_scripts) {
    // This also checks this lease, session, seed pin and active transaction.
    (void)ReadPendingPaymentsInTransaction(pin);
    CheckedHdAddresses checked;
    AuthenticateHdInventory(db_,owner_.master_seed_,nullptr,&checked.paths);
    { IssuedStatement imported(db_,"SELECT EXISTS(SELECT 1 FROM addresses WHERE account=-1)");
      IssuanceCheck(db_,sqlite3_step(imported.value.get()),SQLITE_ROW);
      checked.imported=sqlite3_column_int(imported.value.get(),0)!=0;imported.Done(); }
    const auto text=[](sqlite3_stmt* row,int col) {
        if(sqlite3_column_type(row,col)!=SQLITE_TEXT)throw std::runtime_error("Recovery inventory text type invalid");
        const auto* bytes=static_cast<const char*>(sqlite3_column_blob(row,col));const int n=sqlite3_column_bytes(row,col);
        if(!bytes||n<=0||std::memchr(bytes,0,n))throw std::runtime_error("Recovery inventory text invalid");
        return std::string(bytes,n);
    };
    std::map<std::vector<uint8_t>,std::string> signing;
    std::set<std::string> signing_addresses;
    const bool wallet_column=IssuanceWalletColumn(db_,"addresses");
    const std::string sql="SELECT address,script_pubkey,"+std::string(wallet_column?"wallet_id":"1")+" FROM addresses ORDER BY address";
    IssuedStatement addresses(db_,sql.c_str());int rc;size_t count=0;
    while((rc=sqlite3_step(addresses.value.get()))==SQLITE_ROW) {
        if(++count>65536)throw std::runtime_error("Recovery address inventory capacity exceeded");
        auto* q=addresses.value.get();const auto address=text(q,0),encoded=text(q,1);
        if(sqlite3_column_type(q,2)!=SQLITE_INTEGER||sqlite3_column_int64(q,2)!=owner_.current_wallet_id_)
            throw std::runtime_error("Recovery address wallet mismatch");
        std::vector<uint8_t> script;
        if(!util::unhex(encoded,script)||script.empty())throw std::runtime_error("Recovery address script invalid");
        const auto key=ResolveSigningKeyInTransaction(util::hex(script),pin,&checked);
        if(!key||key->script!=script||!signing.emplace(script,address).second)
            throw std::runtime_error("Recovery address signing owner unavailable or ambiguous");
        signing_addresses.insert(address);
    }
    IssuanceCheck(db_,rc,SQLITE_DONE);
    // Historical imports have their own exact authenticated script/address
    // owner. They do not require a fabricated address/path companion row.
    const auto historical=ReadHistoricalImportScriptsInTransaction(&pin);
    for(const auto& [script,address]:historical) {
        const auto [found,inserted]=signing.emplace(script,address);
        if(!inserted && found->second!=address)
            throw std::runtime_error("Recovery historical and recorded address owners disagree");
        signing_addresses.insert(address);
    }
    // Reverse inventory: a missing address row cannot hide a present import.
    for(const auto* table:{"imported_keys","taproot_keys"}) {
        IssuedStatement exists(db_,"SELECT 1 FROM sqlite_schema WHERE type='table' AND name=?");exists.Text(1,table);
        const int found=sqlite3_step(exists.value.get());if(found==SQLITE_DONE)continue;
        IssuanceCheck(db_,found,SQLITE_ROW);exists.Done();
        const auto query=std::string("SELECT address FROM ")+table+" ORDER BY address";
        IssuedStatement imports(db_,query.c_str());size_t imported=0;
        while((rc=sqlite3_step(imports.value.get()))==SQLITE_ROW) {
            if(++imported>65536)throw std::runtime_error("Recovery imported inventory capacity exceeded");
            const auto address=text(imports.value.get(),0);
            if(!signing_addresses.contains(address))
                throw std::runtime_error("Recovery import address binding missing");
        }
        IssuanceCheck(db_,rc,SQLITE_DONE);
    }
    std::map<std::vector<uint8_t>,std::string> pq_scripts;
    const auto path=owner_.GetV7P2MRStorePath();
    if(path.empty())throw std::runtime_error("Recovery PQ inventory path unavailable");
    std::error_code error;const auto status=wallet::Utf8SymlinkStatus(path,error);
    if(error&&error!=std::errc::no_such_file_or_directory)throw std::runtime_error("Recovery PQ storage unavailable");
    if(std::filesystem::exists(status)) {
        wallet::V7P2MRStore store;
        if(store.OpenExistingReadOnly(path)!=wallet::V7P2MRStore::OpenResult::Ok)
            throw std::runtime_error("Recovery PQ storage invalid");
        const auto rows=store.CaptureKeysByWallet(owner_.current_wallet_id_);
        struct Master {wallet::AeadKey value{};~Master(){OPENSSL_cleanse(value.data(),value.size());}} master;
        auto initial=owner_.loadOwnedPqMaster(owner_.master_seed_);
        struct ClearInitial {std::optional<std::array<uint8_t,32>>& value;
            ~ClearInitial(){if(value)OPENSSL_cleanse(value->data(),value->size());}} clear_initial{initial};
        if(!rows.empty()&&!owner_.pq_master_key_loaded_&&!initial)
            throw std::runtime_error("Recovery PQ master unavailable");
        if(owner_.pq_master_key_loaded_)master.value=owner_.pq_master_key_;
        else if(initial)master.value=*initial;
        bool durable_master=initial.has_value();
        if(initial&&owner_.pq_master_key_loaded_&&CRYPTO_memcmp(initial->data(),master.value.data(),32)!=0)
            throw std::runtime_error("Recovery PQ initial owner mismatch");
        IssuedStatement wrapper(db_,"SELECT value FROM settings WHERE key='v7_pq_master_key_encrypted'");
        const auto wrapped=sqlite3_step(wrapper.value.get());
        if(wrapped==SQLITE_ROW) {
            std::vector<uint8_t> ciphertext;const auto encoded=text(wrapper.value.get(),0);wrapper.Done();
            if(!owner_.wallet_encrypted_||owner_.encryption_key_.size()!=32||!util::unhex(encoded,ciphertext)||ciphertext.size()!=60)
                throw std::runtime_error("Recovery PQ wrapper invalid");
            struct Secret {std::string value;~Secret(){secureClearString(value);}} plain;
            plain.value=owner_.decryptData(std::string(ciphertext.begin(),ciphertext.end()),owner_.encryption_key_);
            if(plain.value.size()!=32||CRYPTO_memcmp(plain.value.data(),master.value.data(),32)!=0)
                throw std::runtime_error("Recovery PQ durable owner mismatch");
            durable_master=true;
        } else IssuanceCheck(db_,wrapped,SQLITE_DONE);
        if(!rows.empty()&&!durable_master)throw std::runtime_error("Recovery PQ durable master unavailable");
        for(const auto& record:rows) {
            wallet::SecureSeed plaintext;const auto& encrypted=record.encrypted_seed;
            if(wallet::OpenSeedSecure(encrypted.ciphertext,encrypted.nonce,encrypted.tag,master.value,&plaintext)!=wallet::AeadOpenResult::Ok)
                throw std::runtime_error("Recovery PQ authentication failed");
            wallet::SecureKeypair pair(consensus::pq::ml_dsa_65::KeygenFromSeed(plaintext.bytes()));
            std::array<uint8_t,32> root{};const uint8_t scheme=consensus::pq::SCHEME_ID_ML_DSA_65;
            crypto::CSHA256().Write(&scheme,1).Write(pair.pubkey().data(),pair.pubkey().size()).Finalize(root.data());
            const auto& row=record.metadata;const auto decoded=wallet::DecodeP2MRAddress(row.address);
            if(pair.pubkey()!=row.pubkey||root!=row.merkle_root||!decoded||decoded->merkle_root!=root||
               !pq_scripts.emplace(wallet::BuildP2MRScriptPubKey(root),row.derivation_path).second)
                throw std::runtime_error("Recovery PQ key binding invalid");
            if(authenticated_pq_scripts) {
                (void)AdoptP2MRIssuanceIntent(db_,row,wallet::BuildP2MRScriptPubKey(root));
                WatchStoredP2MRKey(db_,row,wallet::BuildP2MRScriptPubKey(root));
            }
        }
    }
    IssuedStatement watched(db_,"SELECT script_pubkey,path,is_change FROM watch_scripts ORDER BY script_pubkey");
    std::set<std::vector<uint8_t>> matched_pq;size_t watched_count=0;
    while((rc=sqlite3_step(watched.value.get()))==SQLITE_ROW) {
        if(++watched_count>65536)throw std::runtime_error("Recovery watch inventory capacity exceeded");
        auto* q=watched.value.get();const auto* bytes=static_cast<const uint8_t*>(sqlite3_column_blob(q,0));const int n=sqlite3_column_bytes(q,0);
        if(sqlite3_column_type(q,0)!=SQLITE_BLOB||!bytes||n<=0||n>10000||sqlite3_column_type(q,2)!=SQLITE_INTEGER)
            throw std::runtime_error("Recovery watched script invalid");
        const std::vector<uint8_t> script(bytes,bytes+n);const auto claim=text(q,1);
        const auto pq=pq_scripts.find(script);
        if(pq!=pq_scripts.end()) {
            if(claim!=pq->second||sqlite3_column_int64(q,2)!=0||!matched_pq.insert(script).second)
                throw std::runtime_error("Recovery PQ recognition binding invalid");
        } else if(!signing.contains(script)&&(claim.starts_with("m/")||claim.starts_with("tr("))&&
                  (sqlite3_column_int64(q,2)!=0||!IsTrackedCovenant(db_,script,claim))) {
            throw std::runtime_error("Recovery orphan signing claim");
        }
        // Other explicit watch-only registrations stay recognition metadata.
        // They acquire no signing key or invented account/path here.
    }
    IssuanceCheck(db_,rc,SQLITE_DONE);
    if(matched_pq.size()!=pq_scripts.size())throw std::runtime_error("Recovery PQ recognition owner missing");
    if(authenticated_pq_scripts)*authenticated_pq_scripts=std::move(pq_scripts);
}

std::vector<PendingPaymentInput> WalletManager::DatabaseLease::ReadShieldCandidatesInTransaction(
    const RecoverySeed& pin) {
    const auto pending=ReadPendingPaymentsInTransaction(pin);
    std::set<std::pair<std::string,uint32_t>> reserved;
    for(const auto& payment:pending)for(const auto& input:payment.inputs)
        if(!reserved.emplace(input.txid,input.vout).second)
            throw std::runtime_error("Retained ordinary input ownership overlaps");
    IssuedStatement rows(db_,"SELECT txid,vout,amount,script_pubkey,is_spent FROM utxos WHERE wallet_id=? AND is_spent=0 ORDER BY amount DESC,txid,vout");
    rows.Int(1,owner_.current_wallet_id_);
    std::vector<PendingPaymentInput> result;std::set<std::pair<std::string,uint32_t>> seen;
    size_t count=0,script_bytes=0;int rc;
    while((rc=sqlite3_step(rows.value.get()))==SQLITE_ROW){
        if(++count>65536)throw std::runtime_error("Shield candidate inventory capacity exceeded");
        const auto text=[&](int column,size_t maximum){
            if(sqlite3_column_type(rows.value.get(),column)!=SQLITE_TEXT)
                throw std::runtime_error("Shield wallet coin text has invalid type");
            const auto* data=static_cast<const char*>(sqlite3_column_blob(rows.value.get(),column));
            const auto size=sqlite3_column_bytes(rows.value.get(),column);
            if(!data||size<=0||size>static_cast<int>(maximum))throw std::runtime_error("Shield wallet coin text has invalid length");
            return std::string(data,size);
        };
        const auto txid=text(0,64),script_text=text(3,20000);
        if(sqlite3_column_type(rows.value.get(),1)!=SQLITE_INTEGER||
           sqlite3_column_type(rows.value.get(),2)!=SQLITE_INTEGER||
           sqlite3_column_type(rows.value.get(),4)!=SQLITE_INTEGER||sqlite3_column_int64(rows.value.get(),4)!=0)
            throw std::runtime_error("Shield wallet coin integers have invalid type");
        const auto index=sqlite3_column_int64(rows.value.get(),1),amount=sqlite3_column_int64(rows.value.get(),2);
        if(index<0||uint64_t(index)>UINT32_MAX||amount<=0)throw std::runtime_error("Shield wallet coin amount or index invalid");
        (void)PaymentSum(0,static_cast<uint64_t>(amount));
        std::vector<uint8_t> hash,script;
        if(txid.size()!=64||!util::unhex(txid,hash)||hash.size()!=32||util::hex(hash)!=txid||
           !util::unhex(script_text,script)||script.empty()||util::hex(script)!=script_text||
           !seen.emplace(txid,static_cast<uint32_t>(index)).second)
            throw std::runtime_error("Shield wallet coin encoding or identity invalid");
        if(script.size()>16*1024*1024-script_bytes)throw std::runtime_error("Shield candidate scripts exceed capacity");
        script_bytes+=script.size();
        if(reserved.count({txid,static_cast<uint32_t>(index)})||
           owner_.locked_utxos_.count(txid+":"+std::to_string(index)))continue;
        const bool taproot=script.size()==34&&script[0]==0x51&&script[1]==0x20;
        const bool p2wpkh=script.size()==22&&script[0]==0&&script[1]==20;
        if(!taproot&&!p2wpkh)continue; // No fabricated path or unsupported signer fallback.
        const auto key=ResolveSigningKeyInTransaction(script_text,pin);
        if(!key)continue; // Recognized watch-only coins are not signing owners.
        if((taproot&&key->policy!=SigningKeyPolicy::TaprootCanonical&&key->policy!=SigningKeyPolicy::TaprootHistoricalImport)||
           (p2wpkh&&key->policy!=SigningKeyPolicy::Untweaked))continue;
        result.push_back({txid,static_cast<uint32_t>(index),static_cast<uint64_t>(amount),std::move(script)});
    }
    IssuanceCheck(db_,rc,SQLITE_DONE);
    return result;
}

void WalletManager::DatabaseLease::ValidateUnreservedInputsInTransaction(
    const RecoverySeed& pin,std::span<const PendingPaymentInput> inputs) {
    const auto pending=ReadPendingPaymentsInTransaction(pin); // validates lease, pin and active transaction
    if(inputs.empty()||inputs.size()>1024)throw std::runtime_error("Transparent reservation input count unsupported");
    std::set<std::pair<std::string,uint32_t>> used;
    for(const auto& payment:pending)for(const auto& coin:payment.inputs)
        if(!used.emplace(coin.txid,coin.vout).second)throw std::runtime_error("Retained ordinary input ownership overlaps");
    for(const auto& coin:inputs){
        (void)PaymentSum(0,coin.amount_una);
        std::vector<uint8_t> hash;
        if(coin.txid.size()!=64||!util::unhex(coin.txid,hash)||hash.size()!=32||
           util::hex(hash)!=coin.txid||!coin.amount_una||
           coin.script.empty()||!used.emplace(coin.txid,coin.vout).second)
            throw std::runtime_error("Transparent input is malformed or already reserved");
        if(owner_.locked_utxos_.count(coin.txid+":"+std::to_string(coin.vout)))
            throw std::runtime_error("Transparent input manually locked");
        IssuedStatement q(db_,"SELECT amount,script_pubkey,is_spent FROM utxos WHERE wallet_id=? AND txid=? AND vout=?");
        q.Int(1,owner_.current_wallet_id_);q.Text(2,coin.txid);q.Int(3,coin.vout);
        IssuanceCheck(db_,sqlite3_step(q.value.get()),SQLITE_ROW);
        if(sqlite3_column_type(q.value.get(),0)!=SQLITE_INTEGER||sqlite3_column_int64(q.value.get(),0)<0||
           uint64_t(sqlite3_column_int64(q.value.get(),0))!=coin.amount_una||
           sqlite3_column_type(q.value.get(),1)!=SQLITE_TEXT||
           sqlite3_column_type(q.value.get(),2)!=SQLITE_INTEGER||sqlite3_column_int64(q.value.get(),2)!=0)
            throw std::runtime_error("Transparent wallet coin is unavailable");
        const auto* bytes=static_cast<const char*>(sqlite3_column_blob(q.value.get(),1));const int size=sqlite3_column_bytes(q.value.get(),1);
        std::vector<uint8_t> script;
        if(!bytes||size<=0||!util::unhex(std::string(bytes,size),script)||script!=coin.script)
            throw std::runtime_error("Transparent wallet coin script changed");
        q.Done();
        if(!ResolveSigningKeyInTransaction(util::hex(coin.script),pin))
            throw std::runtime_error("Transparent wallet coin signing owner unavailable");
    }
}

std::vector<PendingPaymentInput> WalletManager::DatabaseLease::ReadSnapshotShieldCandidatesInTransaction(
        const RecoverySeed& pin,uint32_t height,const uint256& base,const std::string& root){
    const auto pending=ReadPendingPaymentsInTransaction(pin); // Exact lease/seed/SQL transaction.
    std::set<std::pair<std::string,uint32_t>> reserved;
    for(const auto& payment:pending)for(const auto& input:payment.inputs)
        if(!reserved.emplace(input.txid,input.vout).second)throw std::runtime_error("Snapshot input owners overlap");
    const auto candidates=owner_.ReadSnapshotCandidatesOwned();
    std::vector<PendingPaymentInput> result;
    for(const auto& coin:candidates){
        IssuedStatement cohort(db_,"SELECT base_height,base_block,source_root FROM wallet_snapshot_candidates WHERE wallet_id=? AND txid=? AND vout=?");
        cohort.Int(1,owner_.current_wallet_id_);cohort.Text(2,coin.txid);cohort.Int(3,coin.vout);
        IssuanceCheck(db_,sqlite3_step(cohort.value.get()),SQLITE_ROW);
        const auto same=[&](int column,const std::string& text){const auto* p=sqlite3_column_blob(cohort.value.get(),column);
            return sqlite3_column_type(cohort.value.get(),column)==SQLITE_TEXT&&p&&
                sqlite3_column_bytes(cohort.value.get(),column)==int(text.size())&&std::memcmp(p,text.data(),text.size())==0;};
        if(sqlite3_column_type(cohort.value.get(),0)!=SQLITE_INTEGER||sqlite3_column_int64(cohort.value.get(),0)!=height||
            !same(1,base.GetHex())||!same(2,root))throw std::runtime_error("Snapshot input candidate cohort changed");
        cohort.Done();
        // A candidate must never resurrect ANY ordinary wallet row, spent or
        // otherwise, nor acquire a competing current/retained input owner.
        IssuedStatement ordinary(db_,"SELECT 1 FROM utxos WHERE wallet_id=? AND txid=? AND vout=?");
        ordinary.Int(1,owner_.current_wallet_id_);ordinary.Text(2,coin.txid);ordinary.Int(3,coin.vout);
        const auto present=sqlite3_step(ordinary.value.get());
        if(present==SQLITE_ROW)continue;IssuanceCheck(db_,present,SQLITE_DONE);
        if(reserved.contains({coin.txid,coin.vout})||owner_.locked_utxos_.contains(coin.txid+":"+std::to_string(coin.vout)))continue;
        std::vector<uint8_t> script;
        if(!util::unhex(coin.script_pubkey,script))throw std::runtime_error("Snapshot input script invalid");
        const bool taproot=script.size()==34&&script[0]==0x51&&script[1]==0x20;
        const bool p2wpkh=script.size()==22&&script[0]==0&&script[1]==20;
        if(!taproot&&!p2wpkh)continue;
        const auto key=ResolveSigningKeyInTransaction(coin.script_pubkey,pin);
        if(!key||(taproot&&key->policy!=SigningKeyPolicy::TaprootCanonical&&key->policy!=SigningKeyPolicy::TaprootHistoricalImport)||
            (p2wpkh&&key->policy!=SigningKeyPolicy::Untweaked))continue;
        result.push_back({coin.txid,coin.vout,coin.amount_una,std::move(script)});
    }
    std::sort(result.begin(),result.end(),[](const auto& a,const auto& b){
        if(a.amount_una!=b.amount_una)return a.amount_una>b.amount_una;
        return std::tie(a.txid,a.vout)<std::tie(b.txid,b.vout);});
    return result;
}

void WalletManager::DatabaseLease::ValidateSnapshotShieldInputsInTransaction(const RecoverySeed& pin,
        std::span<const PendingPaymentInput> inputs,uint32_t height,const uint256& base,const std::string& root){
    if(inputs.empty()||inputs.size()>1024)throw std::runtime_error("Snapshot input count unsupported");
    const auto candidates=ReadSnapshotShieldCandidatesInTransaction(pin,height,base,root);
    std::set<std::pair<std::string,uint32_t>> used;
    for(const auto& input:inputs){
        if(!used.emplace(input.txid,input.vout).second||!std::any_of(candidates.begin(),candidates.end(),[&](const auto& coin){
            return coin.txid==input.txid&&coin.vout==input.vout&&coin.amount_una==input.amount_una&&coin.script==input.script;}))
            throw std::runtime_error("Snapshot input wallet candidate/signing owner changed");
    }
}

void WalletManager::DatabaseLease::ValidatePostBaseShieldOwnersInTransaction(
        const RecoverySeed& pin,std::span<const PendingPaymentInput> inputs){
    const auto pending=ReadPendingPaymentsInTransaction(pin); // Exact live lease/seed/transaction.
    if(inputs.empty()||inputs.size()>1024)throw std::runtime_error("Post-base input count unsupported");
    std::set<std::pair<std::string,uint32_t>> used;
    for(const auto& payment:pending)for(const auto& input:payment.inputs)
        if(!used.emplace(input.txid,input.vout).second)throw std::runtime_error("Post-base pending input owners overlap");
    for(const auto& input:inputs){
        (void)PaymentSum(0,input.amount_una);std::vector<uint8_t> hash;
        if(input.txid.size()!=64||!util::unhex(input.txid,hash)||hash.size()!=32||util::hex(hash)!=input.txid||
           !input.amount_una||input.script.empty()||input.script.size()>10000||!used.emplace(input.txid,input.vout).second||
           owner_.locked_utxos_.contains(input.txid+":"+std::to_string(input.vout)))
            throw std::runtime_error("Post-base input malformed, reserved or manually locked");
        // These are genuinely NEW outputs, never an alternate interpretation
        // of ANY ordinary row (spent or otherwise) or frozen candidate row.
        for(const auto* table:{"utxos","wallet_snapshot_candidates"}){
            const auto sql=std::string("SELECT 1 FROM ")+table+" WHERE wallet_id=? AND txid=? AND vout=?";
            IssuedStatement row(db_,sql.c_str());
            row.Int(1,owner_.current_wallet_id_);row.Text(2,input.txid);row.Int(3,input.vout);
            if(sqlite3_step(row.value.get())!=SQLITE_DONE)
                throw std::runtime_error("Post-base input overlaps an existing ordinary/frozen namespace");
        }
        const auto key=ResolveSigningKeyInTransaction(util::hex(input.script),pin);
        const bool taproot=input.script.size()==34&&input.script[0]==0x51&&input.script[1]==0x20;
        const bool p2wpkh=input.script.size()==22&&input.script[0]==0&&input.script[1]==20;
        if(!key||key->script!=input.script||(!taproot&&!p2wpkh)||
           (taproot&&key->policy!=SigningKeyPolicy::TaprootCanonical&&key->policy!=SigningKeyPolicy::TaprootHistoricalImport)||
           (p2wpkh&&key->policy!=SigningKeyPolicy::Untweaked))
            throw std::runtime_error("Post-base input signing owner unavailable");
    }
}

std::optional<PendingPayment> WalletManager::DatabaseLease::FindPaymentRequestInTransaction(
    const RecoverySeed& pin,const PendingPaymentIntent& intent) {
    ValidatePaymentRequest(intent);
    auto records=ReadPendingPaymentsInTransaction(pin);
    // A request whose payment a recovery set aside is never issued again.
    for(auto& p:owner_.ReadSetAsidePaymentsOwned(pin.Bytes()))records.push_back(std::move(p));
    return FindPaymentRequestInRecords(records,intent);
}

std::optional<PendingPayment> WalletManager::DatabaseLease::FindPaymentRequest(
    const RecoverySeed& pin, const PendingPaymentIntent& intent) {
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ || &pin.owner_!=&owner_ ||
       !db_ || db_!=owner_.db_ || session_!=owner_.database_session_ || owner_.recovery_seeds_!=1)
        throw std::runtime_error("Payment request owner does not match wallet lease");
    ValidatePaymentRequest(intent);
    IssuedAddressTransaction transaction(db_);
    auto records = owner_.ReadPendingPaymentsOwned(pin.Bytes());
    // A request whose payment a recovery set aside is never issued again.
    for (auto& p : owner_.ReadSetAsidePaymentsOwned(pin.Bytes())) records.push_back(std::move(p));
    auto result = FindPaymentRequestInRecords(records, intent);
    transaction.Commit();
    return result;
}

namespace {

// The normal history trigger must still invalidate arbitrary history changes.
// Only StagePayment may preserve an existing receipt across its exact typed
// unconfirmed append. The comparison covers all present main-database user
// tables and schema, including key/account/archive owners. It cannot establish
// missing history or turn an absent/invalid receipt into a recovery baseline.
class PendingPaymentBaseline {
    using Hash=std::array<unsigned char,SHA256_DIGEST_LENGTH>;
    using Snapshot=std::map<std::string,std::vector<Hash>>;
    sqlite3* db_;
    std::optional<std::string> receipt_;
    Snapshot before_;
    const bool pending_owner_change_;
    static constexpr size_t kMaxRows=1000000,kMaxBytes=64*1024*1024;
    static void Require(bool ok) {
        if(!ok)throw std::runtime_error("Pending payment baseline changed or unavailable");
    }
    static std::string Text(sqlite3_stmt* q,int c) {
        Require(sqlite3_column_type(q,c)==SQLITE_TEXT);
        const auto* p=static_cast<const char*>(sqlite3_column_blob(q,c));
        const auto n=sqlite3_column_bytes(q,c);Require(n>=0&&(p||!n));
        return n?std::string(p,n):std::string();
    }
    static std::string Quote(const std::string& name) {
        Require(!name.empty()&&name.find('\0')==std::string::npos);
        std::string q="\"";for(char c:name){q+=c;if(c=='\"')q+=c;}return q+'\"';
    }
    static void Bytes(EVP_MD_CTX* out,const void* data,size_t size) {
        Require(!size||EVP_DigestUpdate(out,data,size)==1);
    }
    static void Number(EVP_MD_CTX* out,uint64_t value) {
        std::array<uint8_t,8> bytes{};for(unsigned n=0;n<8;++n)bytes[n]=uint8_t(value>>(n*8));Bytes(out,bytes.data(),bytes.size());
    }
    static void Field(EVP_MD_CTX* out,sqlite3_stmt* q,int c,size_t& budget) {
        const int type=sqlite3_column_type(q,c);Require(budget>=9);budget-=9;const auto tag=uint8_t(type);Bytes(out,&tag,1);
        if(type==SQLITE_NULL){Number(out,0);return;}
        if(type==SQLITE_INTEGER){Number(out,static_cast<uint64_t>(sqlite3_column_int64(q,c)));return;}
        if(type==SQLITE_FLOAT){const double value=sqlite3_column_double(q,c);uint64_t bits;
            static_assert(sizeof(bits)==sizeof(value));std::memcpy(&bits,&value,sizeof(bits));Number(out,bits);return;}
        Require(type==SQLITE_TEXT||type==SQLITE_BLOB);
        const auto* data=static_cast<const char*>(sqlite3_column_blob(q,c));const auto size=sqlite3_column_bytes(q,c);
        Require(size>=0&&(data||!size)&&size_t(size)<=budget);budget-=size_t(size);Number(out,uint64_t(size));Bytes(out,data,size_t(size));
    }
    Snapshot Capture(const std::string& appended={}) const {
        Require(!sqlite3_get_autocommit(db_));Snapshot result;size_t rows=0,budget=kMaxBytes;
        const auto read=[&](const std::string& key,const std::string& sql) {
            IssuedStatement q(db_,sql.c_str());
            if(key=="transactions"&&!appended.empty())q.Text(1,appended);
            int rc;auto& hashes=result[key];
            while((rc=sqlite3_step(q.value.get()))==SQLITE_ROW) {
                Require(++rows<=kMaxRows);
                // Hash SQLite-owned fields directly: no plaintext row/key copy
                // or additional secret cache is allocated by the comparison.
                std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> row(EVP_MD_CTX_new(),EVP_MD_CTX_free);
                Require(row&&EVP_DigestInit_ex(row.get(),EVP_sha256(),nullptr)==1);
                int id=-1;
                for(int c=0;c<sqlite3_column_count(q.value.get());++c) {
                    const auto* name=sqlite3_column_name(q.value.get(),c);Require(name);
                    if(std::string_view(name)=="id")id=c;
                }
                const bool owner=key=="wallet_meta"&&id>=0&&sqlite3_column_type(q.value.get(),id)==SQLITE_INTEGER&&sqlite3_column_int64(q.value.get(),id)==1;
                for(int c=0;c<sqlite3_column_count(q.value.get());++c) {
                    const auto* column=sqlite3_column_name(q.value.get(),c);Require(column);
                    const std::string_view name=column;
                    if(owner&&((pending_owner_change_&&name=="pending_payment_owner")||name=="runtime_ordinary_receipt"||name=="runtime_ordinary_invalid"))continue;
                    Field(row.get(),q.value.get(),c,budget);
                }
                Hash hash{};unsigned length=0;Require(EVP_DigestFinal_ex(row.get(),hash.data(),&length)==1&&length==hash.size());
                hashes.push_back(hash);
            }
            Require(rc==SQLITE_DONE);std::sort(hashes.begin(),hashes.end());
        };
        read("#schema","SELECT type,name,tbl_name,sql FROM sqlite_master WHERE substr(name,1,7)<>'sqlite_'");
        std::vector<std::string> tables;
        {IssuedStatement q(db_,"SELECT name FROM sqlite_master WHERE type='table' AND substr(name,1,7)<>'sqlite_' ORDER BY name");int rc;
         while((rc=sqlite3_step(q.value.get()))==SQLITE_ROW){Require(tables.size()<4096);tables.push_back(Text(q.value.get(),0));}
         Require(rc==SQLITE_DONE);}
        for(const auto& table:tables) {
            Require(table!="#schema");std::string sql="SELECT * FROM "+Quote(table);
            if(table=="transactions"&&!appended.empty())sql+=" WHERE txid<>? OR txid IS NULL";
            read(table,sql);
        }
        return result;
    }
    void Guards() const {
        for(const auto* table:{"utxos","transactions","watch_scripts","addresses","tip","sync_meta"})for(const auto* action:{"INSERT","UPDATE","DELETE"}) {
            const auto name=std::string("runtime_ordinary_")+table+"_"+action;
            const auto expected="CREATE TRIGGER "+name+" AFTER "+action+" ON "+table+
                " BEGIN UPDATE wallet_meta SET runtime_ordinary_invalid=1,runtime_ordinary_receipt=NULL WHERE id=1 AND runtime_ordinary_receipt IS NOT NULL; END";
            IssuedStatement q(db_,"SELECT sql FROM sqlite_master WHERE type='trigger' AND name=?");q.Text(1,name);
            Require(sqlite3_step(q.value.get())==SQLITE_ROW&&Text(q.value.get(),0)==expected);q.Done();
        }
    }
public:
    // Called after the optional pending column has been installed, inside the
    // existing FULL payment transaction. No caller-owned transaction is closed.
    explicit PendingPaymentBaseline(sqlite3* db,bool pending_owner_change=true):db_(db),pending_owner_change_(pending_owner_change) {
        Require(db_&&!sqlite3_get_autocommit(db_));unsigned found=0;
        {IssuedStatement q(db_,"PRAGMA table_info(wallet_meta)");int rc;
         while((rc=sqlite3_step(q.value.get()))==SQLITE_ROW){const auto name=Text(q.value.get(),1);
            if(name=="runtime_ordinary_receipt")found|=1;if(name=="runtime_ordinary_invalid")found|=2;}
         Require(rc==SQLITE_DONE&&(found==0||found==3));}
        if(!found)return;
        IssuedStatement q(db_,"SELECT runtime_ordinary_receipt,runtime_ordinary_invalid FROM wallet_meta WHERE id=1");
        Require(sqlite3_step(q.value.get())==SQLITE_ROW&&sqlite3_column_type(q.value.get(),1)==SQLITE_INTEGER);
        const auto invalid=sqlite3_column_int64(q.value.get(),1);Require(invalid==0||invalid==1);
        if(!invalid&&sqlite3_column_type(q.value.get(),0)!=SQLITE_NULL) {
            const auto* data=static_cast<const char*>(sqlite3_column_blob(q.value.get(),0));const int n=sqlite3_column_bytes(q.value.get(),0);
            Require(sqlite3_column_type(q.value.get(),0)==SQLITE_BLOB&&data&&n>0&&n<=2048);receipt_=std::string(data,n);
        }
        q.Done();if(receipt_){
            Guards();std::set<std::string> columns;IssuedStatement schema(db_,"PRAGMA table_info(transactions)");int rc;
            while((rc=sqlite3_step(schema.value.get()))==SQLITE_ROW)Require(columns.insert(Text(schema.value.get(),1)).second);
            Require(rc==SQLITE_DONE&&columns==std::set<std::string>{"id","wallet_id","txid","address","amount","confirmations","category","label","time","is_coinbase","height"});
            before_=Capture();
        }
    }
    // The shield caller validates the exact appended row before and after this
    // operation. Unlike ordinary payment append, its pending owner is immutable.
    void FinishShield(const std::string& txid) {
        Require(!pending_owner_change_);
        if(!receipt_)return;
        Guards();Require(Capture(txid)==before_);
        IssuedStatement save(db_,"UPDATE wallet_meta SET runtime_ordinary_receipt=?,runtime_ordinary_invalid=0 WHERE id=1");
        save.Blob(1,receipt_->data(),int(receipt_->size()));save.Done(true);
        Guards();Require(Capture(txid)==before_);
        IssuedStatement receipt(db_,"SELECT runtime_ordinary_receipt,runtime_ordinary_invalid FROM wallet_meta WHERE id=1");
        Require(sqlite3_step(receipt.value.get())==SQLITE_ROW&&sqlite3_column_type(receipt.value.get(),0)==SQLITE_BLOB&&
            sqlite3_column_type(receipt.value.get(),1)==SQLITE_INTEGER&&sqlite3_column_int64(receipt.value.get(),1)==0);
        const auto* data=static_cast<const char*>(sqlite3_column_blob(receipt.value.get(),0));const int n=sqlite3_column_bytes(receipt.value.get(),0);
        Require(data&&n>=0&&std::string_view(data,size_t(n))==*receipt_);receipt.Done();
    }
    void Finish(const PendingPayment& payment,int wallet_id,const std::string& sealed) {
        if(!receipt_)return;
        const auto check_append=[&]() {
            IssuedStatement q(db_,"SELECT wallet_id,address,amount,confirmations,category,label,time,is_coinbase,height,id FROM transactions WHERE txid=?");q.Text(1,payment.txid);
            Require(sqlite3_step(q.value.get())==SQLITE_ROW);
            const auto integer=[&](int c,int64_t value){return sqlite3_column_type(q.value.get(),c)==SQLITE_INTEGER&&sqlite3_column_int64(q.value.get(),c)==value;};
            const auto spent=PaymentSum(PaymentIntentTotal(payment.intent),payment.fee_una);
            Require(integer(0,wallet_id)&&Text(q.value.get(),1)==payment.intent.address&&
                (sqlite3_column_type(q.value.get(),2)==SQLITE_FLOAT||sqlite3_column_type(q.value.get(),2)==SQLITE_INTEGER)&&
                sqlite3_column_double(q.value.get(),2)==-static_cast<double>(spent)/1e8&&integer(3,0)&&
                Text(q.value.get(),4)=="send"&&Text(q.value.get(),5)==payment.intent.label&&integer(6,payment.created_at)&&integer(7,0)&&integer(8,0)&&
                sqlite3_column_type(q.value.get(),9)==SQLITE_INTEGER&&sqlite3_column_int64(q.value.get(),9)>0);q.Done();
            IssuedStatement p(db_,"SELECT pending_payment_owner FROM wallet_meta WHERE id=1");
            Require(sqlite3_step(p.value.get())==SQLITE_ROW&&sqlite3_column_type(p.value.get(),0)==SQLITE_BLOB);
            const auto* data=static_cast<const char*>(sqlite3_column_blob(p.value.get(),0));const int n=sqlite3_column_bytes(p.value.get(),0);
            Require(data&&n>=0&&std::string_view(data,size_t(n))==sealed);p.Done();
        };
        Guards();check_append();Require(Capture(payment.txid)==before_);
        // Preserve this exact existing receipt, not a newly computed cursor or
        // readiness claim. Triggers remain enabled throughout the transition.
        IssuedStatement save(db_,"UPDATE wallet_meta SET runtime_ordinary_receipt=?,runtime_ordinary_invalid=0 WHERE id=1");
        save.Blob(1,receipt_->data(),int(receipt_->size()));save.Done(true);
        check_append();Require(Capture(payment.txid)==before_);
        IssuedStatement receipt(db_,"SELECT runtime_ordinary_receipt,runtime_ordinary_invalid FROM wallet_meta WHERE id=1");
        Require(sqlite3_step(receipt.value.get())==SQLITE_ROW&&sqlite3_column_type(receipt.value.get(),0)==SQLITE_BLOB&&
            sqlite3_column_type(receipt.value.get(),1)==SQLITE_INTEGER&&sqlite3_column_int64(receipt.value.get(),1)==0);
        const auto* data=static_cast<const char*>(sqlite3_column_blob(receipt.value.get(),0));const int n=sqlite3_column_bytes(receipt.value.get(),0);
        Require(data&&n>=0&&std::string_view(data,size_t(n))==*receipt_);receipt.Done();
    }
};

} // namespace

namespace {
class PaymentAppendSavepoint {
    sqlite3* db_;bool owned_=false;
public:
    explicit PaymentAppendSavepoint(sqlite3* db):db_(db) {
        if(!db_||sqlite3_get_autocommit(db_))throw std::runtime_error("Payment append requires an active transaction");
        IssuedStatement policy(db_,"PRAGMA synchronous");
        IssuanceCheck(db_,sqlite3_step(policy.value.get()),SQLITE_ROW);
        if(sqlite3_column_type(policy.value.get(),0)!=SQLITE_INTEGER||sqlite3_column_int64(policy.value.get(),0)!=2)
            throw std::runtime_error("Payment append requires FULL durability");
        policy.Done();
        IssuanceCheck(db_,sqlite3_exec(db_,"SAVEPOINT wallet_payment_append",nullptr,nullptr,nullptr),SQLITE_OK);
        owned_=true;
    }
    ~PaymentAppendSavepoint() {
        if(!owned_||sqlite3_get_autocommit(db_))return;
        if(sqlite3_exec(db_,"ROLLBACK TO wallet_payment_append",nullptr,nullptr,nullptr)!=SQLITE_OK||
           sqlite3_exec(db_,"RELEASE wallet_payment_append",nullptr,nullptr,nullptr)!=SQLITE_OK)std::terminate();
    }
    void Release(){IssuanceCheck(db_,sqlite3_exec(db_,"RELEASE wallet_payment_append",nullptr,nullptr,nullptr),SQLITE_OK);owned_=false;}
    PaymentAppendSavepoint(const PaymentAppendSavepoint&)=delete;
    PaymentAppendSavepoint& operator=(const PaymentAppendSavepoint&)=delete;
};
}

void WalletManager::DatabaseLease::StagePayment(const RecoverySeed& pin,const UnsignedTransaction& input,
                                               const Transaction& signed_tx,const PendingPaymentIntent& intent) {
    StagePaymentOwned(pin,input,signed_tx,intent,false);
}
void WalletManager::DatabaseLease::StagePaymentInTransaction(const RecoverySeed& pin,const UnsignedTransaction& input,
                                               const Transaction& signed_tx,const PendingPaymentIntent& intent) {
    StagePaymentOwned(pin,input,signed_tx,intent,true);
}
void WalletManager::DatabaseLease::StagePaymentOwned(const RecoverySeed& pin,const UnsignedTransaction& input,
        const Transaction& signed_tx,const PendingPaymentIntent& intent,bool caller_transaction) {
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ || &pin.owner_!=&owner_ ||
       !db_ || db_!=owner_.db_ || session_!=owner_.database_session_ || owner_.recovery_seeds_!=1)
        throw std::runtime_error("Payment owner does not match wallet lease");
    if(caller_transaction&&sqlite3_get_autocommit(db_))
        throw std::runtime_error("Payment append lost its caller transaction");
    if(input.tx.Serialize(TxSerializationMode::WithoutWitness)!=signed_tx.Serialize(TxSerializationMode::WithoutWitness) ||
       input.selected_utxos.size()!=signed_tx.vin.size())throw std::runtime_error("Payment signing body changed");
    // Exact explicit recipients plus at most one authenticated change output.
    // This API never replaces another retained body or reuses its reservations.
    const auto recipients=PaymentRecipients(intent);std::vector<uint8_t> change;
    if(input.change_amount) {
        change=PaymentScript(input.change_address);
        if(!(caller_transaction ? ResolveSigningKeyInTransaction(util::hex(change),pin) : ResolveSigningKey(util::hex(change),pin)))
            throw std::runtime_error("Payment change owner unavailable");
    }
    std::vector<std::pair<std::vector<uint8_t>,uint64_t>> expected,actual;
    for (const auto& recipient : recipients) expected.emplace_back(PaymentScript(recipient.address), recipient.amount_una);
    if(input.change_amount)expected.emplace_back(change,input.change_amount);
    for(const auto& out:signed_tx.vout)actual.emplace_back(out.scriptPubKey,out.value.GetUna());
    std::sort(expected.begin(),expected.end());std::sort(actual.begin(),actual.end());
    if(expected!=actual)throw std::runtime_error("Payment outputs differ from authorized intent");
    PendingPayment p;p.txid=signed_tx.GetTxid().AsUint256().GetHex();p.signed_body=signed_tx.Serialize(TxSerializationMode::WithWitness);
    p.intent=intent;p.created_at=std::time(nullptr);uint64_t total=0,outputs=0;
    for(const auto& c:input.selected_utxos) {
        if(c.is_confidential)throw std::runtime_error("Confidential payment input unsupported");
        p.inputs.push_back({c.GetTxIdHex(),c.vout,c.value.GetUna(),c.spk});total=PaymentSum(total,c.value.GetUna());
    }
    for(const auto& out:signed_tx.vout)outputs=PaymentSum(outputs,out.value.GetUna());
    if(total<outputs)throw std::runtime_error("Payment outputs exceed inputs");p.fee_una=total-outputs;
    if(p.fee_una!=input.fee)throw std::runtime_error("Payment fee differs from signed builder result");
    ValidatePayment(p);
    std::unique_ptr<IssuedAddressTransaction> transaction;
    std::unique_ptr<PaymentAppendSavepoint> append;
    if(caller_transaction) {
        (void)PaymentIdentity(db_); // Existing authenticated owner only; no enrollment.
        append=std::make_unique<PaymentAppendSavepoint>(db_);
    } else {
        (void)EnsureDeliveryIdentity(); // Separate existing identity prerequisite, not a recovery certificate.
        transaction=std::make_unique<IssuedAddressTransaction>(db_);
    }
    const bool installed=PaymentColumn(db_);
    auto records=owner_.ReadPendingPaymentsOwned(pin.Bytes());
    if (p.intent.request && FindPaymentRequestInRecords(records, p.intent))
        throw std::runtime_error("Payment request already retained; resolve its existing body");
    if (p.intent.request && FindPaymentRequestInRecords(owner_.ReadSetAsidePaymentsOwned(pin.Bytes()), p.intent))
        throw std::runtime_error("Payment request was set aside when this wallet was recovered; it is not issued again");
    for(const auto& c:p.inputs) {
        if(owner_.locked_utxos_.count(c.txid+":"+std::to_string(c.vout)))throw std::runtime_error("Payment input manually locked");
        IssuedStatement q(db_,"SELECT amount,script_pubkey,is_spent FROM utxos WHERE wallet_id=? AND txid=? AND vout=?");
        q.Int(1,owner_.current_wallet_id_);q.Text(2,c.txid);q.Int(3,c.vout);
        IssuanceCheck(db_,sqlite3_step(q.value.get()),SQLITE_ROW);
        if(sqlite3_column_type(q.value.get(),0)!=SQLITE_INTEGER || sqlite3_column_int64(q.value.get(),0)<0 ||
           uint64_t(sqlite3_column_int64(q.value.get(),0))!=c.amount_una || sqlite3_column_type(q.value.get(),1)!=SQLITE_TEXT ||
           sqlite3_column_type(q.value.get(),2)!=SQLITE_INTEGER || sqlite3_column_int64(q.value.get(),2)!=0)
            throw std::runtime_error("Payment selected coin no longer available");
        const auto* text=static_cast<const char*>(sqlite3_column_blob(q.value.get(),1));const int size=sqlite3_column_bytes(q.value.get(),1);
        std::vector<uint8_t> script;
        if(!text || size<=0 || !util::unhex(std::string(text,size),script) || script!=c.script)
            throw std::runtime_error("Payment selected coin script changed");
        q.Done();
    }
    // Exact retries are observable through getPendingPayments; they do not
    // silently sign another body or replace the retained operation's history.
    records.push_back(p);
    PaymentSecret plain{EncodePayments(PaymentIdentity(db_),records)},key{PaymentKey(pin.Bytes())};
    const auto sealed=owner_.encryptData(plain.value,key.value);
    if(!installed)IssuanceCheck(db_,sqlite3_exec(db_,"ALTER TABLE wallet_meta ADD COLUMN pending_payment_owner BLOB",nullptr,nullptr,nullptr),SQLITE_OK);
    // A retained payment adds a new history row; an existing row is never an
    // implicit replacement or authorization to preserve a recovery receipt.
    {IssuedStatement existing(db_,"SELECT 1 FROM transactions WHERE txid=?");existing.Text(1,p.txid);existing.Done();}
    PendingPaymentBaseline baseline(db_);
    IssuedStatement save(db_,"UPDATE wallet_meta SET pending_payment_owner=? WHERE id=1");save.Blob(1,sealed.data(),int(sealed.size()));save.Done(true);
    IssuedStatement history(db_,"INSERT INTO transactions(wallet_id,txid,address,amount,confirmations,category,label,time,is_coinbase,height) VALUES(?,?,?,?,0,'send',?,?,0,0)");
    history.Int(1,owner_.current_wallet_id_);history.Text(2,p.txid);history.Text(3,p.intent.address);
    const auto spent=PaymentSum(PaymentIntentTotal(p.intent),p.fee_una);
    IssuanceCheck(db_,sqlite3_bind_double(history.value.get(),4,-static_cast<double>(spent)/1e8),SQLITE_OK);
    history.Text(5,p.intent.label);history.Int(6,p.created_at);history.Done(true);
    baseline.Finish(p,owner_.current_wallet_id_,sealed);
    if(append)append->Release();
    else transaction->Commit();
}

namespace { std::atomic<uint64_t> g_shield_history_validations{0}; }
uint64_t WalletManager::DatabaseLease::ShieldHistoryValidations() noexcept{return g_shield_history_validations.load();}
void WalletManager::DatabaseLease::ValidateShieldHistoryInTransaction(
        const RecoverySeed& pin,const ShieldHistory& expected) {
    g_shield_history_validations.fetch_add(1,std::memory_order_relaxed);
    if(thread_!=std::this_thread::get_id() || pin.thread_!=thread_ || &pin.owner_!=&owner_ ||
       !db_ || db_!=owner_.db_ || session_!=owner_.database_session_ || owner_.recovery_seeds_!=1 ||
       sqlite3_get_autocommit(db_))throw std::runtime_error("Shield history owner unavailable");
    std::vector<uint8_t> id;
    if(expected.txid.size()!=64||!util::unhex(expected.txid,id)||id.size()!=32||util::hex(id)!=expected.txid||
       !expected.debit_una||expected.debit_una>uint64_t(MAX_SUPPLY_UNA_CONST)||expected.created_at<=0||
       expected.address.size()>128||expected.address.find('\0')!=std::string::npos)
        throw std::runtime_error("Shield history summary malformed");
    IssuedStatement row(db_,"SELECT wallet_id,address,amount,category,label,time,is_coinbase,height,confirmations FROM transactions WHERE txid=?");
    row.Text(1,expected.txid);IssuanceCheck(db_,sqlite3_step(row.value.get()),SQLITE_ROW);
    const auto text=[&](int c,std::string_view wanted){const auto* bytes=static_cast<const char*>(sqlite3_column_blob(row.value.get(),c));const auto n=sqlite3_column_bytes(row.value.get(),c);
        return sqlite3_column_type(row.value.get(),c)==SQLITE_TEXT&&n>=0&&size_t(n)==wanted.size()&&(!n||bytes)&&(!n||std::string_view(bytes,size_t(n))==wanted);};
    const auto integer=[&](int c,int64_t wanted){return sqlite3_column_type(row.value.get(),c)==SQLITE_INTEGER&&sqlite3_column_int64(row.value.get(),c)==wanted;};
    if(!integer(0,owner_.current_wallet_id_)||!text(1,expected.address)||
       (sqlite3_column_type(row.value.get(),2)!=SQLITE_FLOAT&&sqlite3_column_type(row.value.get(),2)!=SQLITE_INTEGER)||
       sqlite3_column_double(row.value.get(),2)!=-static_cast<double>(expected.debit_una)/1e8||
       !text(3,"shield")||!text(4,"")||!integer(5,expected.created_at)||!integer(6,0)||
       sqlite3_column_type(row.value.get(),7)!=SQLITE_INTEGER||sqlite3_column_int64(row.value.get(),7)<0||
       sqlite3_column_type(row.value.get(),8)!=SQLITE_INTEGER||sqlite3_column_int64(row.value.get(),8)<0)
        throw std::runtime_error("Shield history differs from authenticated operation");
    row.Done();
}
void WalletManager::DatabaseLease::StageShieldHistoryInTransaction(
        const RecoverySeed& pin,const ShieldHistory& expected,bool already_ready) {
    // Authenticate existing ordinary reservations under this lease before any
    // new row. The Orchard caller independently authenticated its full catalog.
    (void)ReadPendingPaymentsInTransaction(pin);
    PaymentAppendSavepoint append(db_);
    if(already_ready){ValidateShieldHistoryInTransaction(pin,expected);append.Release();return;}
    {IssuedStatement prior(db_,"SELECT 1 FROM transactions WHERE txid=?");prior.Text(1,expected.txid);prior.Done();}
    PendingPaymentBaseline baseline(db_,false);
    IssuedStatement row(db_,"INSERT INTO transactions(wallet_id,txid,address,amount,confirmations,category,label,time,is_coinbase,height) VALUES(?,?,?,?,0,'shield','',?,0,0)");
    row.Int(1,owner_.current_wallet_id_);row.Text(2,expected.txid);row.Text(3,expected.address);
    IssuanceCheck(db_,sqlite3_bind_double(row.value.get(),4,-static_cast<double>(expected.debit_una)/1e8),SQLITE_OK);
    row.Int(5,expected.created_at);row.Done(true);
    ValidateShieldHistoryInTransaction(pin,expected);baseline.FinishShield(expected.txid);ValidateShieldHistoryInTransaction(pin,expected);
    append.Release(); // The actual Ready owner still must commit the FULL outer transaction.
}

WalletManager::DatabaseLease::~DatabaseLease() noexcept {
    if (thread_ != std::this_thread::get_id()) std::terminate();
    if (owner_.database_leases_ == 1 && owner_.recovery_seeds_) std::terminate();
    // Entry was in autocommit and no other thread can use this connection.
    // An unfinished transaction therefore belongs to this lease group, never
    // an unrelated caller. Nested same-thread operations must not roll back
    // the outer job; the last lease prevents it escaping into the next job.
    if (owner_.database_leases_ == 1 && db_ && !sqlite3_get_autocommit(db_)) {
        if (sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
    }
    --owner_.database_leases_;
    if (sqlite_mutex_) sqlite3_mutex_leave(sqlite_mutex_);
}

std::unique_ptr<WalletManager::DatabaseLease> WalletManager::AcquireDatabaseLease() {
    return std::unique_ptr<DatabaseLease>(new DatabaseLease(*this));
}

sqlite3* WalletManager::getCurrentDatabase() const {
    return db_;
}

void WalletManager::setSetting(const std::string& key, const std::string& value, const std::string& wallet, const std::string& network) {
    if (!db_) throw std::runtime_error("Database not initialized");

    // NOTE: wallet and network parameters are ignored - per-wallet database provides implicit context
    sqlite3_stmt* stmt;
    const char* sql = R"(
        INSERT OR REPLACE INTO settings (key, value, updated_at)
        VALUES (?, ?, strftime('%s','now'))
    )";

    if (!SqlLog::prepare(&stmt, db_, sql, "settings-upsert")) {
        throw std::runtime_error("Failed to prepare settings upsert");
    }

    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, value.c_str(), -1, SQLITE_STATIC);

    if (!SqlLog::exec(stmt, "settings-upsert")) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("Failed to set setting: " + key);
    }

    sqlite3_finalize(stmt);
}

std::string WalletManager::getSetting(const std::string& key, const std::string& wallet, const std::string& network) const {
    if (!db_) return "";
    
    sqlite3_stmt* stmt;
    // Per-wallet database: settings table only has key, value columns (no wallet, network)
    const char* sql = "SELECT value FROM settings WHERE key = ? LIMIT 1";

    if (!SqlLog::prepare(&stmt, db_, sql, "settings-get")) {
        return "";
    }

    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_STATIC);
    
    std::string result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* value = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (value) result = value;
    }
    
    sqlite3_finalize(stmt);
    return result;
}

bool WalletManager::hasSetting(const std::string& key, const std::string& wallet, const std::string& network) const {
    return !getSetting(key, wallet, network).empty();
}

void WalletManager::setMiningAddress(const std::string& address, const std::string& wallet, const std::string& network) {
    // Validate address ownership if wallet is specified
    if (!wallet.empty() && !isAddressMine(address)) {
        throw std::runtime_error("Address not owned by wallet: " + wallet);
    }
    
    // Set mining address (wallet context is implicit in per-wallet database)
    sqlite3_stmt* stmt;
    const char* sql = R"(
        INSERT OR REPLACE INTO settings (key, value, updated_at)
        VALUES ('mining_address', ?, strftime('%s','now'))
    )";

    if (!SqlLog::prepare(&stmt, db_, sql, "mining-address-set")) {
        throw std::runtime_error("Failed to prepare mining address setting");
    }

    sqlite3_bind_text(stmt, 1, address.c_str(), -1, SQLITE_STATIC);

    if (!SqlLog::exec(stmt, "mining-address-set")) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("Failed to set mining address");
    }

    sqlite3_finalize(stmt);
}

std::string WalletManager::getMiningAddress(const std::string& wallet, const std::string& network) const {
    return getSetting("mining_address", wallet, network);
}

// Wallet encryption/decryption methods
void WalletManager::rewriteEncryptionPolicy(const std::string &old_passphrase,
                                            const std::string &new_passphrase, bool encrypted) {
    auto lease = AcquireDatabaseLease();
    if (!lease || !db_ || current_wallet_id_ < 0 || recovery_seeds_)
        throw std::runtime_error("Wallet encryption owner unavailable");
    if (encrypted && new_passphrase.empty())
        throw std::runtime_error("Passphrase cannot be empty");
    IssuedAddressTransaction transaction(db_);
    struct Secret {
        std::string value;
        ~Secret() { secureClearString(value); }
    } old_key, new_key, pq_plain;
    struct Seed {
        std::vector<uint8_t> value;
        ~Seed() { secureClearBytes(value); }
    } seed;
    const bool was_encrypted = wallet_encrypted_;
    const auto read_text = [](sqlite3_stmt *q, int col) {
        if (sqlite3_column_type(q, col) != SQLITE_TEXT)
            throw std::runtime_error("Invalid encryption text field");
        const auto *p = reinterpret_cast<const char *>(sqlite3_column_text(q, col));
        const int n = sqlite3_column_bytes(q, col);
        if (!p || n < 0)
            throw std::runtime_error("Missing encryption text field");
        return std::string(p, n);
    };
    const auto setting = [&](const char *name) -> std::optional<std::string> {
        IssuedStatement q(db_, "SELECT value FROM settings WHERE key=?");
        q.Text(1, name);
        const int rc = sqlite3_step(q.value.get());
        if (rc == SQLITE_DONE)
            return std::nullopt;
        IssuanceCheck(db_, rc, SQLITE_ROW);
        auto value = read_text(q.value.get(), 0);
        q.Done();
        return value;
    };
    const auto policy = setting("wallet_encrypted");
    if ((policy && *policy != (was_encrypted ? "1" : "0")) || (!policy && was_encrypted))
        throw std::runtime_error("Wallet encryption policy mismatch");
    {
        IssuedStatement q(db_, "SELECT encrypted FROM encryption_metadata WHERE id=1");
        const int rc = sqlite3_step(q.value.get());
        if (rc == SQLITE_ROW) {
            if (sqlite3_column_type(q.value.get(), 0) != SQLITE_INTEGER ||
                sqlite3_column_int64(q.value.get(), 0) != (was_encrypted ? 1 : 0))
                throw std::runtime_error("Wallet encryption metadata mismatch");
            q.Done();
        } else {
            IssuanceCheck(db_, rc, SQLITE_DONE);
            if (was_encrypted)
                throw std::runtime_error("Wallet encryption metadata missing");
        }
    }
    if (was_encrypted) {
        const auto salt = setting("wallet_salt"), verify = setting("wallet_verify_hash");
        std::vector<uint8_t> salt_bytes, expected;
        if (!salt || !verify || !util::unhex(*salt, salt_bytes) || salt_bytes.size() != 32 ||
            !util::unhex(*verify, expected) || expected.size() != 32)
            throw std::runtime_error("Wallet encryption credentials missing");
        const std::string binary_salt(reinterpret_cast<const char *>(salt_bytes.data()),
                                      salt_bytes.size());
        old_key.value = deriveKey(old_passphrase, binary_salt);
        const auto verified = [&] {
            std::array<uint8_t, 32> hash{};
            ::sha256(reinterpret_cast<const uint8_t *>(old_key.value.data()), old_key.value.size(),
                     hash.data());
            return CRYPTO_memcmp(hash.data(), expected.data(), 32) == 0;
        };
        if (!verified()) {
            secureClearString(old_key.value);
            old_key.value = deriveKeyLegacy(old_passphrase, binary_salt);
            if (!verified())
                throw std::runtime_error("Invalid passphrase");
        }
        if (!wallet_locked_ && !encryption_key_.empty() && old_key.value != encryption_key_)
            throw std::runtime_error("Live encryption owner mismatch");
    }
    auto loaded = loadMasterSeed(was_encrypted ? old_passphrase : "");
    if (!loaded || loaded->size() != 64)
        throw std::runtime_error("Existing wallet seed unavailable");
    seed.value = std::move(*loaded);
    (void)ReadPendingPaymentsOwned(seed.value);
    if (!master_seed_.empty() && !ConstantTimeEqual(seed.value, master_seed_))
        throw std::runtime_error("Existing wallet seed mismatch");
    const auto pq = setting("v7_pq_master_key_encrypted");
    if (pq && !pq->empty()) {
        // There is no existing unencrypted P2MR master-key representation.
        // Refuse that policy change before effects instead of losing its owner.
        if (!was_encrypted || !encrypted)
            throw std::runtime_error("P2MR master key requires encrypted wallet policy");
        std::vector<uint8_t> bytes;
        if (!util::unhex(*pq, bytes) || bytes.size() != 60)
            throw std::runtime_error("P2MR master key wrapper invalid");
        pq_plain.value = decryptData(
            std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()), old_key.value);
        if (pq_plain.value.size() != 32)
            throw std::runtime_error("P2MR master key invalid");
        if (pq_master_key_loaded_ &&
            CRYPTO_memcmp(pq_plain.value.data(), pq_master_key_.data(), 32) != 0)
            throw std::runtime_error("Live P2MR master key mismatch");
    } else if (encrypted) {
        // A restored wallet's master (issued when the restore opened it, before
        // this encryption) is wrapped with the new passphrase now, not at first
        // unlock: an older release opening the wallet in between would find no
        // wrapper, generate a master of its own at first unlock, and the two
        // would then disagree. Only when the initial owner authenticates and
        // carries no master; a generated master keeps being wrapped at its
        // first authenticated unlock, and a damaged or foreign owner gets no
        // wrapper here.
        std::optional<std::array<uint8_t, 32>> initial;
        bool owner_ok = true;
        try { initial = loadInitialPqMaster(seed.value); } catch (const std::exception&) { owner_ok = false; }
        if (initial) OPENSSL_cleanse(initial->data(), initial->size());
        if (owner_ok && !initial) {
            auto recovered = loadRecoveredPqMaster(seed.value);
            if (recovered) {
                pq_plain.value.assign(reinterpret_cast<const char*>(recovered->data()), recovered->size());
                OPENSSL_cleanse(recovered->data(), recovered->size());
            }
        }
    }
    std::string salt_hex, verify_hex;
    if (encrypted) {
        std::array<uint8_t, 32> salt{}, verify{};
        if (RAND_bytes(salt.data(), salt.size()) != 1)
            throw std::runtime_error("Encryption salt generation failed");
        new_key.value = deriveKey(
            new_passphrase, std::string(reinterpret_cast<const char *>(salt.data()), salt.size()));
        ::sha256(reinterpret_cast<const uint8_t *>(new_key.value.data()), new_key.value.size(),
                 verify.data());
        salt_hex = util::hex(std::vector<uint8_t>(salt.begin(), salt.end()));
        verify_hex = util::hex(std::vector<uint8_t>(verify.begin(), verify.end()));
    }
    // Prepare all view authority while failure can still roll back, keeping the
    // same seed and authenticated account identity across the policy change.
    std::vector<ShieldedIncomingViewingKey> incoming, outgoing;
    std::vector<ShieldedRecipientViewingAuthority> recipients;
    struct ClearViews {
        std::vector<ShieldedIncomingViewingKey> &incoming;
        std::vector<ShieldedIncomingViewingKey> &outgoing;
        std::vector<ShieldedRecipientViewingAuthority> &recipients;
        ~ClearViews() {
            if (!incoming.empty())
                OPENSSL_cleanse(incoming.data(), incoming.size() * sizeof(incoming[0]));
            if (!outgoing.empty())
                OPENSSL_cleanse(outgoing.data(), outgoing.size() * sizeof(outgoing[0]));
            if (!recipients.empty())
                OPENSSL_cleanse(recipients.data(), recipients.size() * sizeof(recipients[0]));
        }
    } clear_views{incoming, outgoing, recipients};
    for (uint32_t account = 0; account < 4; ++account) {
        auto keys =
            wallet::shielded::DeriveShieldedAccount(seed.value.data(), seed.value.size(), account);
        ScopedShieldedAccountKeys guard(keys);
        incoming.push_back(keys.ivk);
        outgoing.push_back(keys.ovk);
        recipients.push_back({keys.ivk, keys.ak, keys.nvk});
    }
    const auto validate_scalar = [](const std::string &bytes) {
        if (bytes.size() != 32)
            throw std::runtime_error("Invalid imported key length");
        struct Key {
            std::array<uint8_t, 32> value{};
            ~Key() { OPENSSL_cleanse(value.data(), value.size()); }
        } key;
        std::copy(bytes.begin(), bytes.end(), key.value.begin());
        std::array<uint8_t, 32> pub{};
        int parity = 0;
        if (!TaprootKeys::DeriveXOnlyPubkey(key.value, pub, parity))
            throw std::runtime_error("Invalid imported private key");
        return pub;
    };
    bool taproot = false;
    {
        IssuedStatement q(db_,
                          "SELECT 1 FROM sqlite_schema WHERE type='table' AND name='taproot_keys'");
        const int rc = sqlite3_step(q.value.get());
        if (rc == SQLITE_ROW) {
            taproot = true;
            q.Done();
        } else
            IssuanceCheck(db_, rc, SQLITE_DONE);
    }
    if (taproot) {
        IssuedStatement q(
            db_,
            "SELECT address,internal_privkey,internal_pubkey,output_pubkey,is_privkey_encrypted "
            "FROM taproot_keys ORDER BY address");
        int rc;
        while ((rc = sqlite3_step(q.value.get())) == SQLITE_ROW) {
            const auto address = read_text(q.value.get(), 0);
            auto *row = q.value.get();
            if (sqlite3_column_type(row, 1) != SQLITE_BLOB ||
                sqlite3_column_bytes(row, 1) != (was_encrypted ? 60 : 32) ||
                sqlite3_column_type(row, 4) != SQLITE_INTEGER ||
                sqlite3_column_int64(row, 4) != (was_encrypted ? 1 : 0))
                throw std::runtime_error("Imported encryption policy mismatch");
            Secret plain, stored;
            const auto *raw = static_cast<const char *>(sqlite3_column_blob(row, 1));
            if (!raw)
                throw std::runtime_error("Imported key missing");
            stored.value.assign(raw, sqlite3_column_bytes(row, 1));
            plain.value = was_encrypted ? decryptData(stored.value, old_key.value) : stored.value;
            const auto internal = validate_scalar(plain.value);
            std::array<uint8_t, 32> output{};
            if (!TaprootKeys::ComputeTweakedPubkey(internal, output))
                throw std::runtime_error("Imported output invalid");
            for (int col : {2, 3}) {
                if (sqlite3_column_type(row, col) != SQLITE_BLOB ||
                    sqlite3_column_bytes(row, col) != 32 || !sqlite3_column_blob(row, col) ||
                    CRYPTO_memcmp(sqlite3_column_blob(row, col),
                                  col == 2 ? internal.data() : output.data(), 32) != 0)
                    throw std::runtime_error("Imported public binding mismatch");
            }
            const auto &network = Params().name;
            if (address != TaprootKeys::CreateTaprootAddress(output, network == "regtest" ? "rdin"
                                                                     : network == "testnet"
                                                                         ? "tdin"
                                                                         : "din"))
                throw std::runtime_error("Imported address binding mismatch");
            Secret replacement;
            replacement.value = encrypted ? encryptData(plain.value, new_key.value) : plain.value;
            secureClearString(stored.value);
            stored.value.swap(replacement.value);
            IssuedStatement write(db_, "UPDATE taproot_keys SET "
                                       "internal_privkey=?,is_privkey_encrypted=? WHERE address=?");
            write.Blob(1, stored.value.data(), int(stored.value.size()));
            write.Int(2, encrypted ? 1 : 0);
            write.Text(3, address);
            write.Done(true);
        }
        IssuanceCheck(db_, rc, SQLITE_DONE);
    }
    {
        IssuedStatement q(db_,
                          "SELECT address,private_key_enc FROM imported_keys ORDER BY address");
        int rc;
        while ((rc = sqlite3_step(q.value.get())) == SQLITE_ROW) {
            const auto address = read_text(q.value.get(), 0);
            Secret stored, plain;
            stored.value = read_text(q.value.get(), 1);
            if (was_encrypted) {
                plain.value = decryptData(stored.value, old_key.value);
                if (plain.value.size() == 32)
                    validate_scalar(plain.value);
                else {
                    std::vector<uint8_t> bytes;
                    if (plain.value.size() != 64 || !util::unhex(plain.value, bytes))
                        throw std::runtime_error("Legacy imported key invalid");
                    Secret decoded;
                    decoded.value.assign(reinterpret_cast<const char *>(bytes.data()),
                                         bytes.size());
                    secureClearBytes(bytes);
                    validate_scalar(decoded.value);
                }
            } else {
                std::vector<uint8_t> bytes;
                if (stored.value.size() != 64 || !util::unhex(stored.value, bytes))
                    throw std::runtime_error("Legacy imported key invalid");
                Secret decoded;
                decoded.value.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
                secureClearBytes(bytes);
                validate_scalar(decoded.value);
                plain.value = stored.value;
            }
            if (encrypted) {
                Secret replacement;
                replacement.value = encryptData(plain.value, new_key.value);
                secureClearString(stored.value);
                stored.value.swap(replacement.value);
            } else if (plain.value.size() == 32) {
                Seed decoded;
                decoded.value.assign(plain.value.begin(), plain.value.end());
                stored.value = util::hex(decoded.value);
            } else
                stored.value = plain.value;
            IssuedStatement write(db_,
                                  "UPDATE imported_keys SET private_key_enc=? WHERE address=?");
            write.Text(1, stored.value);
            write.Text(2, address);
            write.Done(true);
        }
        IssuanceCheck(db_, rc, SQLITE_DONE);
    }
    // Preserve the existing hd_seeds v2 format, without invoking seed replacement
    // or publishing its in-memory cache before the transaction commits.
    std::array<uint8_t, 32> seed_salt{};
    if (RAND_bytes(seed_salt.data(), seed_salt.size()) != 1)
        throw std::runtime_error("Seed salt generation failed");
    struct Derived {
        std::array<uint8_t, 64> value{};
        ~Derived() { OPENSSL_cleanse(value.data(), value.size()); }
    } derived;
    const std::string_view pass = encrypted ? std::string_view(new_passphrase) : std::string_view{};
    dinero::crypto::PBKDF2_HMAC_SHA512(reinterpret_cast<const uint8_t *>(pass.data()), pass.size(),
                                       seed_salt.data(), seed_salt.size(), 600000,
                                       derived.value.data(), derived.value.size());
    Secret seed_key, seed_plain;
    seed_key.value.assign(reinterpret_cast<const char *>(derived.value.data()), 32);
    seed_plain.value.assign(reinterpret_cast<const char *>(seed.value.data()), seed.value.size());
    const auto sealed = encryptData(seed_plain.value, seed_key.value);
    std::string blob(reinterpret_cast<const char *>(seed_salt.data()), seed_salt.size());
    blob += sealed;
    {
        IssuedStatement write(
            db_, "UPDATE hd_seeds SET encrypted_seed=?,salt=?,encryption_version=2 WHERE id=1");
        write.Blob(1, blob.data(), int(blob.size()));
        write.Blob(2, seed_salt.data(), 32);
        write.Done(true);
    }
    const auto set = [&](const char *name, const std::string &value) {
        IssuedStatement q(db_, "INSERT INTO settings(key,value) VALUES(?,?) ON CONFLICT(key) DO "
                               "UPDATE SET value=excluded.value");
        q.Text(1, name);
        q.Text(2, value);
        q.Done(true);
    };
    set("wallet_encrypted", encrypted ? "1" : "0");
    set("wallet_salt", salt_hex);
    set("wallet_verify_hash", verify_hex);
    if (!pq_plain.value.empty()) {
        const auto value = encryptData(pq_plain.value, new_key.value);
        set("v7_pq_master_key_encrypted",
            util::hex(std::vector<uint8_t>(value.begin(), value.end())));
    }
    {
        IssuedStatement meta(
            db_,
            "INSERT INTO "
            "encryption_metadata(id,encrypted,kdf,kdf_iterations,cipher,salt,created_at,updated_at)"
            " VALUES(1,?,'pbkdf2-hmac-sha512',600000,'AES-256-GCM',?,strftime('%s','now'),strftime("
            "'%s','now')) ON CONFLICT(id) DO UPDATE SET "
            "encrypted=excluded.encrypted,kdf=excluded.kdf,kdf_iterations=excluded.kdf_iterations,"
            "cipher=excluded.cipher,salt=excluded.salt,updated_at=excluded.updated_at");
        meta.Int(1, encrypted ? 1 : 0);
        meta.Blob(2, seed_salt.data(), 32);
        meta.Done(true);
    }
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const bool unlocked =
        !encrypted ||
        (was_encrypted && !wallet_locked_ &&
         (unlock_timeout_ <= 0 || unlock_time_ <= 0 || now - unlock_time_ < unlock_timeout_));
    transaction.Commit();
    // Nothing fallible remains: publish only the committed policy, preserving
    // seed-derived account identities and clearing old plaintext caches.
    for (auto &item : private_key_cache_)
        secureClearBytes(item.second);
    private_key_cache_.clear();
    secureClearString(encryption_key_);
    secureClearBytes(master_seed_);
    OPENSSL_cleanse(pq_master_key_.data(), pq_master_key_.size());
    pq_master_key_loaded_ = false;
    wallet_encrypted_ = encrypted;
    wallet_locked_ = !unlocked;
    if (unlocked) {
        master_seed_.swap(seed.value);
        if (encrypted)
            encryption_key_.swap(new_key.value);
        if (!pq_plain.value.empty()) {
            std::memcpy(pq_master_key_.data(), pq_plain.value.data(), 32);
            pq_master_key_loaded_ = true;
        }
    }
    if (!encrypted || !unlocked) {
        unlock_time_ = 0;
        unlock_timeout_ = 0;
    }
    shielded_incoming_viewing_keys_.swap(incoming);
    shielded_outgoing_viewing_keys_.swap(outgoing);
    shielded_recipient_viewing_authorities_.swap(recipients);
}

void WalletManager::encryptWallet(const std::string &passphrase) {
    std::lock_guard<std::recursive_mutex> owner(database_lifecycle_mutex_);
    if (wallet_encrypted_)
        throw std::runtime_error("Wallet is already encrypted");
    rewriteEncryptionPolicy("", passphrase, true);
}
void WalletManager::decryptWallet(const std::string &passphrase) {
    std::lock_guard<std::recursive_mutex> owner(database_lifecycle_mutex_);
    if (!wallet_encrypted_)
        throw std::runtime_error("Wallet is not encrypted");
    rewriteEncryptionPolicy(passphrase, "", false);
}
void WalletManager::changePassphrase(const std::string &oldPassphrase,
                                     const std::string &newPassphrase) {
    std::lock_guard<std::recursive_mutex> owner(database_lifecycle_mutex_);
    if (!wallet_encrypted_)
        throw std::runtime_error("Wallet is not encrypted");
    rewriteEncryptionPolicy(oldPassphrase, newPassphrase, true);
}
std::string WalletManager::getPrimaryAddress() {
    if (primary_address_.empty()) {
        try { derivePrimaryAddresses(); }
        catch (...) {}
    }
    return primary_address_;
}

void WalletManager::derivePrimaryAddresses() {
    // Compute primary transparent address (BIP86, account 0, index 0)
    if (primary_address_.empty()) {
        try {
            // Try: index 0 address from addresses table
            sqlite3_stmt* stmt = nullptr;
            const char* sql = "SELECT address FROM addresses WHERE account = 0 AND idx = 0 AND change = 0 LIMIT 1";
            if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    const char* val = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                    if (val) primary_address_ = val;
                }
                sqlite3_finalize(stmt);
            }

            // Fallback: any din1p address from the addresses table
            if (primary_address_.empty()) {
                stmt = nullptr;
                const char* sql2 = "SELECT address FROM addresses WHERE address LIKE 'din1p%' ORDER BY rowid LIMIT 1";
                if (sqlite3_prepare_v2(db_, sql2, -1, &stmt, nullptr) == SQLITE_OK) {
                    if (sqlite3_step(stmt) == SQLITE_ROW) {
                        const char* val = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                        if (val) primary_address_ = val;
                    }
                    sqlite3_finalize(stmt);
                }
            }

            // Last resort: derive from seed
            if (primary_address_.empty() && HaveMasterSeed()) {
                primary_address_ = getNewAddress("", "taproot");
                WLOG_INFO("[PRIMARY] Derived primary transparent address: " + primary_address_);
            }
        } catch (const std::exception& e) {
            WLOG_WARN("[PRIMARY] Could not derive transparent address: " + std::string(e.what()));
        }
    }

}

void WalletManager::lockWallet() {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (recovery_seeds_) throw std::logic_error("Wallet recovery key is pinned");
    if (!wallet_encrypted_) {
        throw std::runtime_error("Wallet is not encrypted");
    }

    wallet_locked_ = true;
    secureClearString(encryption_key_);
    clearPrivateKeyCache();
    secureClearBytes(master_seed_);
    // V7 PQ master key — scrub alongside v5 secrets.
    // See docs/consensus/V7_WALLET_SCHEMA.md §5b.
    OPENSSL_cleanse(pq_master_key_.data(), pq_master_key_.size());
    pq_master_key_loaded_ = false;
    unlock_timeout_ = 0;
    unlock_time_ = 0;
    ClearDecryptedViews();

    WLOG_INFO("Wallet locked");
}

std::optional<std::array<uint8_t, 32>> WalletManager::loadInitialPqMaster(
    const std::vector<uint8_t>& seed) const {
    if (!db_ || sqlite3_get_autocommit(db_) != 0)
        throw std::logic_error("Initial owner requires the unlock transaction");
    IssuedStatement owner(db_, "SELECT value FROM settings WHERE key=?");
    owner.Text(1, kInitialOwnerSetting);
    const int rc = sqlite3_step(owner.value.get());
    if (rc == SQLITE_DONE) return std::nullopt;
    IssuanceCheck(db_, rc, SQLITE_ROW);
    if (sqlite3_column_type(owner.value.get(), 0) != SQLITE_TEXT)
        throw std::runtime_error("Initial owner type invalid");
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(owner.value.get(), 0));
    const int size = sqlite3_column_bytes(owner.value.get(), 0);
    if (!text || (size != 196 && size != 260))
        throw std::runtime_error("Initial owner envelope invalid");
    std::vector<uint8_t> bytes;
    if (!util::unhex(std::string(text, size), bytes))
        throw std::runtime_error("Initial owner encoding invalid");
    owner.Done();
    struct Secret { std::string value; ~Secret() { secureClearString(value); } } key{InitialOwnerKey(seed)}, plain;
    plain.value = decryptData(std::string(bytes.begin(), bytes.end()), key.value);
    if ((plain.value.size() != 70 && plain.value.size() != 102) || (plain.value.substr(0,5) != "DNI01" && plain.value.substr(0,5) != "DNI02") ||
        (plain.value[5] != 0 && plain.value[5] != 1) ||
        plain.value.size() != (plain.value[5] == 1 ? 102u : 70u))
        throw std::runtime_error("Initial owner payload invalid");
    IssuedStatement id(db_, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
    IssuanceCheck(db_, sqlite3_step(id.value.get()), SQLITE_ROW);
    if (sqlite3_column_type(id.value.get(),0) != SQLITE_BLOB || sqlite3_column_bytes(id.value.get(),0) != 32)
        throw std::runtime_error("Initial owner identity missing");
    const auto* identity = static_cast<const uint8_t*>(sqlite3_column_blob(id.value.get(),0));
    if (!identity || plain.value.substr(6,64) != util::hex(std::vector<uint8_t>(identity,identity+32)))
        throw std::runtime_error("Initial owner identity mismatch");
    id.Done();
    const auto catalog = wallet::OrchardAccountCatalog::Read(db_,seed);
    if ((plain.value.substr(0,5) == "DNI02" && !catalog) ||
        (catalog && catalog->generated != (plain.value[5] == 1)))
        throw std::runtime_error("Initial Orchard catalog owner mismatch");
    std::optional<std::array<uint8_t,32>> result;
    if (plain.value[5] == 1) {
        result.emplace(); std::memcpy(result->data(), plain.value.data()+70,32);
    }
    return result;
}

namespace {
// Refusals of issueRecoveredPqMasterIfEligible that last while a wallet is
// open: a wrapper and store keys are never removed from an open wallet.
constexpr char kRecoveredPqRefusedWrapper[] = "a P2MR master key wrapper already exists";
constexpr char kRecoveredPqRefusedStoreKeys[] = "the P2MR key store already holds keys sealed under another master";
}  // namespace

void WalletManager::ensureRecoveredPqMaster() {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    // An encrypted wallet's master is issued (and wrapped) at unlock.
    if (!db_ || wallet_encrypted_ || master_seed_.size() != 64) return;
    // Nothing to issue without an initial owner, or once a recovered master
    // exists: skip the write transaction then.
    if (getSetting(kInitialOwnerSetting).empty() || !getSetting(kRecoveredPqSetting).empty()) return;
    // Asked once per open wallet when the answer cannot change while it is
    // open: a generated master, or a refusal that only grows
    // (a passphrase wrapper, keys in the store). A refusal that can clear
    // (a store that cannot be read yet) is asked again.
    if (recovered_pq_master_settled_session_ == database_session_) return;
    try {
        IssuedAddressTransaction transaction(db_);
        const auto why = issueRecoveredPqMasterIfEligible(master_seed_);
        transaction.Commit();
        // An issued master is not kept: its setting answers above, and a
        // wallet that lost it is asked again. A generated wallet's (in its
        // initial owner) and the lasting refusals are.
        if ((why.empty() && getSetting(kRecoveredPqSetting).empty()) ||
            why == kRecoveredPqRefusedWrapper || why == kRecoveredPqRefusedStoreKeys)
            recovered_pq_master_settled_session_ = database_session_;
        if (!why.empty() && why != "no initial owner record")
            WLOG_INFO("P2MR master not issued for wallet '" + current_ + "': " + why);
    } catch (const std::exception& e) {
        WLOG_WARN("P2MR master not issued for wallet '" + current_ + "': " + e.what());
    }
}

std::optional<std::array<uint8_t, 32>> WalletManager::loadRecoveredPqMaster(
    const std::vector<uint8_t>& seed) const {
    if (!db_ || sqlite3_get_autocommit(db_) != 0)
        throw std::logic_error("Recovered PQ owner requires a transaction");
    IssuedStatement owner(db_, "SELECT value FROM settings WHERE key=?");
    owner.Text(1, kRecoveredPqSetting);
    const int rc = sqlite3_step(owner.value.get());
    if (rc == SQLITE_DONE) return std::nullopt;
    IssuanceCheck(db_, rc, SQLITE_ROW);
    if (sqlite3_column_type(owner.value.get(), 0) != SQLITE_TEXT)
        throw std::runtime_error("Recovered PQ owner type invalid");
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(owner.value.get(), 0));
    const int size = sqlite3_column_bytes(owner.value.get(), 0);
    std::vector<uint8_t> bytes;
    // AES-GCM of the 102-byte payload: 12-byte nonce + 102 + 16-byte tag, hex.
    if (!text || size != 2 * (12 + 102 + 16) || !util::unhex(std::string(text, size), bytes))
        throw std::runtime_error("Recovered PQ owner encoding invalid");
    owner.Done();
    struct Secret { std::string value; ~Secret() { secureClearString(value); } } key{RecoveredPqKey(seed)}, plain;
    plain.value = decryptData(std::string(bytes.begin(), bytes.end()), key.value);
    if (plain.value.size() != 102 || plain.value.substr(0, 6) != "DNRP01")
        throw std::runtime_error("Recovered PQ owner payload invalid");
    IssuedStatement id(db_, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
    IssuanceCheck(db_, sqlite3_step(id.value.get()), SQLITE_ROW);
    if (sqlite3_column_type(id.value.get(),0) != SQLITE_BLOB || sqlite3_column_bytes(id.value.get(),0) != 32)
        throw std::runtime_error("Recovered PQ owner identity missing");
    const auto* identity = static_cast<const uint8_t*>(sqlite3_column_blob(id.value.get(),0));
    if (!identity || plain.value.substr(6,64) != util::hex(std::vector<uint8_t>(identity,identity+32)))
        throw std::runtime_error("Recovered PQ owner identity mismatch");
    id.Done();
    std::optional<std::array<uint8_t,32>> result;
    result.emplace();
    std::memcpy(result->data(), plain.value.data() + 70, 32);
    return result;
}

std::optional<std::array<uint8_t, 32>> WalletManager::loadOwnedPqMaster(
    const std::vector<uint8_t>& seed) const {
    auto initial = loadInitialPqMaster(seed);
    if (initial) return initial;
    return loadRecoveredPqMaster(seed);
}

std::string WalletManager::issueRecoveredPqMasterIfEligible(const std::vector<uint8_t>& seed) {
    if (!db_ || sqlite3_get_autocommit(db_) != 0)
        throw std::logic_error("Recovered PQ master issuance requires a transaction");
    if (seed.size() != 64) return "no seed";
    const auto setting_present = [&](const char* key) {
        IssuedStatement q(db_, "SELECT 1 FROM settings WHERE key=?");
        q.Text(1, key);
        const int rc = sqlite3_step(q.value.get());
        if (rc == SQLITE_ROW) { q.Done(); return true; }
        IssuanceCheck(db_, rc, SQLITE_DONE);
        return false;
    };
    // Only a restored wallet: its sealed initial owner exists and carries no
    // master. A generated wallet has one; a missing envelope is a legacy or
    // damaged wallet, which never gets a replacement.
    if (!setting_present(kInitialOwnerSetting)) return "no initial owner record";
    {
        auto initial = loadInitialPqMaster(seed);  // throws if damaged or mismatched
        if (initial) { OPENSSL_cleanse(initial->data(), initial->size()); return ""; }
    }
    if (setting_present(kRecoveredPqSetting)) return "";
    // A passphrase wrapper means a master existed before (older releases
    // generated one at first unlock): never replace it.
    if (setting_present("v7_pq_master_key_encrypted")) return kRecoveredPqRefusedWrapper;
    // Nothing may already be sealed under another master.
    const std::string store_path = GetV7P2MRStorePath();
    if (store_path.empty()) return "no open wallet";
    // symlink_status, as every other store reader: a link, even a dangling
    // one (a store on a volume that is not mounted), counts as present.
    std::error_code ec;
    const auto store_status = wallet::Utf8SymlinkStatus(store_path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return "the P2MR key store could not be checked";
    const bool store_exists = std::filesystem::exists(store_status);
    if (store_exists) {
        wallet::V7P2MRStore store;
        if (store.OpenExistingReadOnly(store_path) != wallet::V7P2MRStore::OpenResult::Ok)
            return "the P2MR key store could not be read";
        if (!store.CaptureKeysByWallet(current_wallet_id_).empty())
            return kRecoveredPqRefusedStoreKeys;
    }
    std::string identity;
    {
        IssuedStatement id(db_, "SELECT runtime_delivery_id FROM wallet_meta WHERE id=1");
        IssuanceCheck(db_, sqlite3_step(id.value.get()), SQLITE_ROW);
        if (sqlite3_column_type(id.value.get(),0) != SQLITE_BLOB || sqlite3_column_bytes(id.value.get(),0) != 32)
            return "the wallet identity is missing";
        const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(id.value.get(),0));
        identity = util::hex(std::vector<uint8_t>(bytes, bytes + 32));
        id.Done();
    }
    struct Secret { std::string value; ~Secret() { secureClearString(value); } } key{RecoveredPqKey(seed)}, plain;
    std::array<uint8_t, 32> pq{};
    struct ClearPq { std::array<uint8_t,32>& value; ~ClearPq() { OPENSSL_cleanse(value.data(),value.size()); } } clear_pq{pq};
    if (RAND_bytes(pq.data(), pq.size()) != 1) throw std::runtime_error("Recovered PQ master generation failed");
    plain.value = "DNRP01" + identity;
    plain.value.append(reinterpret_cast<const char*>(pq.data()), pq.size());
    const auto sealed = encryptData(plain.value, key.value);
    // A plain INSERT: a second issuance fails instead of replacing the first.
    IssuedStatement insert(db_, "INSERT INTO settings(key,value,updated_at) VALUES(?,?,strftime('%s','now'))");
    insert.Text(1, kRecoveredPqSetting);
    const auto hex = util::hex(std::vector<uint8_t>(sealed.begin(), sealed.end()));
    insert.Text(2, hex);
    insert.Done(true);
    WLOG_INFO("Issued the P2MR master key of restored wallet '" + current_ + "'");
    return "";
}

void WalletManager::unlockWallet(const std::string& passphrase, int timeoutSeconds) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (recovery_seeds_) throw std::logic_error("Wallet recovery key is pinned");
    if (!wallet_encrypted_) throw std::runtime_error("Wallet is not encrypted");
    auto lease = AcquireDatabaseLease();
    if (!lease || !db_ || current_wallet_id_ < 0)
        throw std::runtime_error("Wallet unlock owner unavailable");
    IssuedAddressTransaction transaction(db_);
    struct Secret {
        std::string value;
        ~Secret() { secureClearString(value); }
    } key, pq;
    struct Seed {
        std::vector<uint8_t> value;
        ~Seed() { secureClearBytes(value); }
    } seed;
    const auto setting = [&](const char* name) -> std::optional<std::string> {
        IssuedStatement q(db_, "SELECT value FROM settings WHERE key=?");
        q.Text(1, name);
        const int rc = sqlite3_step(q.value.get());
        if (rc == SQLITE_DONE) return std::nullopt;
        IssuanceCheck(db_, rc, SQLITE_ROW);
        if (sqlite3_column_type(q.value.get(), 0) != SQLITE_TEXT)
            throw std::runtime_error("Invalid unlock setting type");
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(q.value.get(), 0));
        const int size = sqlite3_column_bytes(q.value.get(), 0);
        if (!text || size < 0) throw std::runtime_error("Invalid unlock setting value");
        std::string value(text, size);
        q.Done();
        return value;
    };
    if (setting("wallet_encrypted") != std::optional<std::string>("1"))
        throw std::runtime_error("Wallet encryption policy mismatch");
    {
        IssuedStatement q(db_, "SELECT encrypted FROM encryption_metadata WHERE id=1");
        IssuanceCheck(db_, sqlite3_step(q.value.get()), SQLITE_ROW);
        if (sqlite3_column_type(q.value.get(),0) != SQLITE_INTEGER ||
            sqlite3_column_int64(q.value.get(),0) != 1)
            throw std::runtime_error("Wallet encryption metadata mismatch");
        q.Done();
    }
    const auto salt = setting("wallet_salt"), verify = setting("wallet_verify_hash");
    std::vector<uint8_t> salt_bytes, expected;
    if (!salt || !verify || !util::unhex(*salt, salt_bytes) || salt_bytes.size() != 32 ||
        !util::unhex(*verify, expected) || expected.size() != 32)
        throw std::runtime_error("Wallet unlock credentials missing");
    const std::string binary_salt(reinterpret_cast<const char*>(salt_bytes.data()), salt_bytes.size());
    key.value = deriveKey(passphrase, binary_salt);
    const auto verified = [&] {
        std::array<uint8_t,32> hash{};
        ::sha256(reinterpret_cast<const uint8_t*>(key.value.data()), key.value.size(), hash.data());
        const bool result = CRYPTO_memcmp(hash.data(), expected.data(), hash.size()) == 0;
        OPENSSL_cleanse(hash.data(), hash.size());
        return result;
    };
    bool legacy = false;
    if (!verified()) {
        secureClearString(key.value);
        key.value = deriveKeyLegacy(passphrase, binary_salt);
        if (!verified()) throw std::runtime_error("Invalid passphrase");
        legacy = true;
    }
    auto loaded = loadMasterSeed(passphrase);
    if (!loaded || loaded->size() != 64)
        throw std::runtime_error("Required wallet seed unavailable");
    seed.value = std::move(*loaded);
    if ((!master_seed_.empty() && !ConstantTimeEqual(seed.value, master_seed_)) ||
        (!encryption_key_.empty() && key.value != encryption_key_))
        throw std::runtime_error("Live wallet unlock owner mismatch");

    // Authenticate any present catalog even when a predecessor owner is absent.
    (void)wallet::OrchardAccountCatalog::Read(db_,seed.value);
    AuthenticateHdInventory(db_,seed.value);

    // Authenticate every present predecessor-format import in the same
    // snapshot before publishing any unlock authority. These records used the
    // historical SHA256(internal_xonly || 0x00) tweak and MAIN address domain;
    // substituting modern TapTweak or the current network changes ownership.
    {
        IssuedStatement inventory(db_, "SELECT address,private_key_enc FROM imported_keys ORDER BY address");
        int rc;
        while ((rc=sqlite3_step(inventory.value.get()))==SQLITE_ROW) {
            const auto text=[&](int col) {
                if (sqlite3_column_type(inventory.value.get(),col)!=SQLITE_TEXT)
                    throw std::runtime_error("Legacy import field type invalid");
                const auto* bytes=static_cast<const char*>(sqlite3_column_blob(inventory.value.get(),col));
                const int size=sqlite3_column_bytes(inventory.value.get(),col);
                if (!bytes || size<=0) throw std::runtime_error("Legacy import field missing");
                return std::string(bytes,size);
            };
            const auto address=text(0);
            Secret stored,plain;
            stored.value=text(1);
            if (stored.value.size()!=60 && stored.value.size()!=92)
                throw std::runtime_error("Legacy import ciphertext length invalid");
            plain.value=decryptData(stored.value,key.value);
            Seed decoded;
            if (plain.value.size()==32) decoded.value.assign(plain.value.begin(),plain.value.end());
            else if (plain.value.size()!=64 || !util::unhex(plain.value,decoded.value) || decoded.value.size()!=32)
                throw std::runtime_error("Legacy import plaintext invalid");
            struct Scalar {
                std::array<uint8_t,32> value{};
                ~Scalar(){OPENSSL_cleanse(value.data(),value.size());}
            } scalar;
            std::copy(decoded.value.begin(),decoded.value.end(),scalar.value.begin());
            std::array<uint8_t,32> internal{},output{},tweak{};
            int parity=0;
            if (!TaprootKeys::DeriveXOnlyPubkey(scalar.value,internal,parity))
                throw std::runtime_error("Legacy import scalar invalid");
            std::array<uint8_t,33> input{};
            std::copy(internal.begin(),internal.end(),input.begin());
            ::SHA256(input.data(),input.size(),tweak.data());
            std::unique_ptr<secp256k1_context,decltype(&secp256k1_context_destroy)> context(
                secp256k1_context_create(SECP256K1_CONTEXT_VERIFY),secp256k1_context_destroy);
            secp256k1_xonly_pubkey point{},result{};secp256k1_pubkey tweaked{};
            if (!context || !secp256k1_xonly_pubkey_parse(context.get(),&point,internal.data()) ||
                !secp256k1_xonly_pubkey_tweak_add(context.get(),&tweaked,&point,tweak.data()) ||
                !secp256k1_xonly_pubkey_from_pubkey(context.get(),&result,nullptr,&tweaked) ||
                !secp256k1_xonly_pubkey_serialize(context.get(),output.data(),&result))
                throw std::runtime_error("Legacy import public binding invalid");
            const auto expected=AddressCodec::encodeP2TR(Network::MAIN,std::vector<uint8_t>(output.begin(),output.end()));
            if (expected.empty() || address!=expected)
                throw std::runtime_error("Legacy import historical address mismatch");
        }
        IssuanceCheck(db_,rc,SQLITE_DONE);
    }

    // Authenticate present modern imported owners and their recorded script
    // bindings under this unlock snapshot. Absence is not a completeness proof.
    {
        IssuedStatement table(db_, "SELECT 1 FROM sqlite_schema WHERE type='table' AND name='taproot_keys'");
        const int found=sqlite3_step(table.value.get());
        if (found==SQLITE_ROW) {
            table.Done();
            IssuedStatement inventory(db_, "SELECT address,internal_privkey,internal_pubkey,output_pubkey,is_privkey_encrypted FROM taproot_keys ORDER BY address");
            const auto text=[](sqlite3_stmt* q,int col) {
                if(sqlite3_column_type(q,col)!=SQLITE_TEXT)
                    throw std::runtime_error("Imported text field invalid");
                const auto* p=static_cast<const char*>(sqlite3_column_blob(q,col));
                const int n=sqlite3_column_bytes(q,col);
                if(!p || n<=0)throw std::runtime_error("Imported text field missing");
                return std::string(p,n);
            };
            const auto integer=[](sqlite3_stmt* q,int col,int expected) {
                return sqlite3_column_type(q,col)==SQLITE_INTEGER &&
                       sqlite3_column_int64(q,col)==expected;
            };
            const auto blob=[](sqlite3_stmt* q,int col,const uint8_t* expected,int n) {
                return sqlite3_column_type(q,col)==SQLITE_BLOB &&
                       sqlite3_column_bytes(q,col)==n && sqlite3_column_blob(q,col) &&
                       CRYPTO_memcmp(sqlite3_column_blob(q,col),expected,n)==0;
            };
            const bool wallet_column=IssuanceWalletColumn(db_,"addresses");
            int rc;
            while((rc=sqlite3_step(inventory.value.get()))==SQLITE_ROW) {
                auto* q=inventory.value.get();
                const auto address=text(q,0);
                if(!integer(q,4,1) || sqlite3_column_type(q,1)!=SQLITE_BLOB ||
                   sqlite3_column_bytes(q,1)!=60 || !sqlite3_column_blob(q,1))
                    throw std::runtime_error("Imported unlock policy invalid");
                Secret stored,plain;
                stored.value.assign(static_cast<const char*>(sqlite3_column_blob(q,1)),60);
                plain.value=decryptData(stored.value,key.value);
                if(plain.value.size()!=32)throw std::runtime_error("Imported scalar length invalid");
                struct Scalar {
                    std::array<uint8_t,32> value{};
                    ~Scalar(){OPENSSL_cleanse(value.data(),value.size());}
                } scalar;
                std::copy(plain.value.begin(),plain.value.end(),scalar.value.begin());
                std::array<uint8_t,32> internal{},output{};int parity=0;
                if(!TaprootKeys::DeriveXOnlyPubkey(scalar.value,internal,parity) ||
                   !TaprootKeys::ComputeTweakedPubkey(internal,output) ||
                   !blob(q,2,internal.data(),32) || !blob(q,3,output.data(),32))
                    throw std::runtime_error("Imported unlock public binding mismatch");
                const auto& network=Params().name;
                if(address!=TaprootKeys::CreateTaprootAddress(output,
                   network=="regtest"?"rdin":network=="testnet"?"tdin":"din"))
                    throw std::runtime_error("Imported unlock address mismatch");
                std::vector<uint8_t> script{0x51,0x20};
                script.insert(script.end(),output.begin(),output.end());
                const auto path="tr("+util::hex(std::vector<uint8_t>(internal.begin(),internal.end())).substr(0,8)+"...)";
                const std::string sql=R"(SELECT m.internal_pubkey,m.derivation_path,w.path,w.is_change,
                    a.account,a.change,a.type,a.script_pubkey,)"+
                    std::string(wallet_column?"a.wallet_id":"1")+R"( FROM taproot_key_mapping m
                    JOIN watch_scripts w ON w.script_pubkey=?
                    JOIN addresses a ON a.address=?
                    WHERE m.output_pubkey=?)";
                IssuedStatement binding(db_,sql.c_str());
                binding.Blob(1,script.data(),int(script.size()));
                binding.Text(2,address);binding.Blob(3,output.data(),32);
                IssuanceCheck(db_,sqlite3_step(binding.value.get()),SQLITE_ROW);
                auto* row=binding.value.get();
                if(!blob(row,0,internal.data(),32) || text(row,1)!=path || text(row,2)!=path ||
                   !integer(row,3,0) || !integer(row,4,-1) || !integer(row,5,0) ||
                   text(row,6)!="p2tr" || text(row,7)!=util::hex(script) || !integer(row,8,1))
                    throw std::runtime_error("Imported unlock script binding mismatch");
                binding.Done();
            }
            IssuanceCheck(db_,rc,SQLITE_DONE);
        } else IssuanceCheck(db_,found,SQLITE_DONE);
    }

    // A restored wallet with nothing sealed under another master gets its
    // own master now, in this transaction, so the wrapper below seals it.
    if (const auto why = issueRecoveredPqMasterIfEligible(seed.value); !why.empty() && why != "no initial owner record")
        WLOG_INFO("P2MR master not issued for wallet '" + current_ + "': " + why);
    // Read every known master owner in the same transaction. A malformed
    // present owner is an error even when another wrapper can be decrypted.
    auto initial = loadOwnedPqMaster(seed.value);
    struct ClearInitial {
        std::optional<std::array<uint8_t,32>>& value;
        ~ClearInitial() { if (value) OPENSSL_cleanse(value->data(), value->size()); }
    } clear_initial{initial};
    const auto wrapped = setting("v7_pq_master_key_encrypted");
    if (wrapped) {
        std::vector<uint8_t> bytes;
        if (!util::unhex(*wrapped, bytes) || bytes.size() != 60)
            throw std::runtime_error("PQ master wrapper invalid");
        pq.value = decryptData(std::string(bytes.begin(),bytes.end()),key.value);
        if (pq.value.size() != 32) throw std::runtime_error("PQ master invalid");
        if (initial && CRYPTO_memcmp(pq.value.data(), initial->data(),32) != 0)
            throw std::runtime_error("PQ master owners disagree");
    } else if (initial) {
        pq.value.assign(reinterpret_cast<const char*>(initial->data()),initial->size());
    }
    if (pq_master_key_loaded_ && (pq.value.size() != 32 ||
        CRYPTO_memcmp(pq.value.data(),pq_master_key_.data(),32) != 0))
        throw std::runtime_error("Live PQ master mismatch");

    // The separate PQ store contributes one immutable statement snapshot.
    // Keep the actual main-wallet lifecycle owner and staged master throughout
    // authentication. This does not make the two databases one atomic owner.
    std::map<std::vector<uint8_t>,std::string> authenticated_pq_scripts;
    {
        const auto path=GetV7P2MRStorePath();
        if(path.empty())throw std::runtime_error("PQ inventory path unavailable");
        std::error_code error;
        const auto status=wallet::Utf8SymlinkStatus(path,error);
        if(error && error!=std::errc::no_such_file_or_directory)
            throw std::runtime_error("PQ inventory storage unavailable");
        if(std::filesystem::exists(status)) {
            wallet::V7P2MRStore store;
            if(store.OpenExistingReadOnly(path)!=wallet::V7P2MRStore::OpenResult::Ok)
                throw std::runtime_error("PQ inventory storage invalid");
            const auto captured=store.CaptureKeysByWallet(current_wallet_id_);
            if(!captured.empty() && pq.value.size()!=32)
                throw std::runtime_error("PQ inventory master unavailable");
            struct Master {
                wallet::AeadKey value{};
                ~Master(){OPENSSL_cleanse(value.data(),value.size());}
            } master;
            if(pq.value.size()==32)std::memcpy(master.value.data(),pq.value.data(),32);
            for(const auto& record:captured) {
                wallet::SecureSeed plaintext;
                const auto& encrypted=record.encrypted_seed;
                if(wallet::OpenSeedSecure(encrypted.ciphertext,encrypted.nonce,encrypted.tag,
                       master.value,&plaintext)!=wallet::AeadOpenResult::Ok)
                    throw std::runtime_error("PQ inventory authentication failed");
                wallet::SecureKeypair pair(consensus::pq::ml_dsa_65::KeygenFromSeed(plaintext.bytes()));
                std::array<uint8_t,32> root{};
                const uint8_t scheme=consensus::pq::SCHEME_ID_ML_DSA_65;
                crypto::CSHA256().Write(&scheme,1).Write(pair.pubkey().data(),pair.pubkey().size()).Finalize(root.data());
                const auto& row=record.metadata;
                const auto decoded=wallet::DecodeP2MRAddress(row.address);
                if(pair.pubkey()!=row.pubkey || root!=row.merkle_root ||
                   !decoded || decoded->merkle_root!=root)
                    throw std::runtime_error("PQ inventory key binding mismatch");
                const auto script=wallet::BuildP2MRScriptPubKey(root);
                (void)AdoptP2MRIssuanceIntent(db_,row,script);
                WatchStoredP2MRKey(db_,row,script);
                IssuedStatement watched(db_,"SELECT path,is_change FROM watch_scripts WHERE script_pubkey=?");
                watched.Blob(1,script.data(),int(script.size()));
                IssuanceCheck(db_,sqlite3_step(watched.value.get()),SQLITE_ROW);
                auto* q=watched.value.get();
                if(sqlite3_column_type(q,0)!=SQLITE_TEXT ||
                   sqlite3_column_bytes(q,0)!=int(row.derivation_path.size()) ||
                   !sqlite3_column_blob(q,0) ||
                   std::memcmp(sqlite3_column_blob(q,0),row.derivation_path.data(),row.derivation_path.size())!=0 ||
                   sqlite3_column_type(q,1)!=SQLITE_INTEGER || sqlite3_column_int64(q,1)!=0)
                    throw std::runtime_error("PQ inventory recognition binding mismatch");
                watched.Done();
                if(!authenticated_pq_scripts.emplace(script,row.derivation_path).second)
                    throw std::runtime_error("PQ inventory script owner ambiguous");
            }
        }
        // Missing storage is not a complete inventory or permission to create
        // any historical master. Watch-only and deleted owners remain unknown.
    }

    std::vector<ShieldedIncomingViewingKey> incoming, outgoing;
    std::vector<ShieldedRecipientViewingAuthority> recipients;
    struct ClearViews {
        std::vector<ShieldedIncomingViewingKey>& incoming;
        std::vector<ShieldedIncomingViewingKey>& outgoing;
        std::vector<ShieldedRecipientViewingAuthority>& recipients;
        ~ClearViews() {
            if (!incoming.empty()) OPENSSL_cleanse(incoming.data(),incoming.size()*sizeof(incoming[0]));
            if (!outgoing.empty()) OPENSSL_cleanse(outgoing.data(),outgoing.size()*sizeof(outgoing[0]));
            if (!recipients.empty()) OPENSSL_cleanse(recipients.data(),recipients.size()*sizeof(recipients[0]));
        }
    } clear_views{incoming,outgoing,recipients};
    for (uint32_t account=0; account<4; ++account) {
        auto keys=wallet::shielded::DeriveShieldedAccount(seed.value.data(),seed.value.size(),account);
        ScopedShieldedAccountKeys guard(keys);
        incoming.push_back(keys.ivk); outgoing.push_back(keys.ovk);
        recipients.push_back({keys.ivk,keys.ak,keys.nvk});
    }
    if (!wrapped && initial) {
        const auto encrypted=encryptData(pq.value,key.value);
        IssuedStatement q(db_, "INSERT INTO settings(key,value,updated_at) VALUES('v7_pq_master_key_encrypted',?,strftime('%s','now'))");
        q.Text(1,util::hex(std::vector<uint8_t>(encrypted.begin(),encrypted.end())));
        q.Done(true);
    }
    const auto now=std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (legacy) WLOG_WARN("Wallet uses legacy HMAC-SHA512 KDF; change password to upgrade");
    (void)ReadPendingPaymentsOwned(seed.value);
    transaction.Commit();
    if(utxo_index_&&!authenticated_pq_scripts.empty())
        utxo_index_->MergeRegisteredAddresses(authenticated_pq_scripts);
    // All fallible validation and persistence precede publication. Swaps leave
    // prior plaintext in scoped buffers for cleansing without changing identity.
    encryption_key_.swap(key.value);
    master_seed_.swap(seed.value);
    OPENSSL_cleanse(pq_master_key_.data(),pq_master_key_.size());
    pq_master_key_loaded_=!pq.value.empty();
    if (pq_master_key_loaded_) std::memcpy(pq_master_key_.data(),pq.value.data(),32);
    shielded_incoming_viewing_keys_.swap(incoming);
    shielded_outgoing_viewing_keys_.swap(outgoing);
    shielded_recipient_viewing_authorities_.swap(recipients);
    unlock_timeout_=timeoutSeconds>0 ? timeoutSeconds : 0;
    unlock_time_=timeoutSeconds>0 ? now : 0;
    wallet_locked_=false;
}

// ═══════════════════════════════════════════════════════════════
// V7 post-quantum wallet accessors (spec V7_WALLET_SCHEMA.md §5b)
// ═══════════════════════════════════════════════════════════════

std::optional<std::array<uint8_t, 32>> WalletManager::GetV7PqMasterKey() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (wallet_locked_) return std::nullopt;
    if (pq_master_key_loaded_) {
        // Return a copy. Caller is responsible for scrubbing.
        std::array<uint8_t, 32> out{};
        std::memcpy(out.data(), pq_master_key_.data(), out.size());
        return out;
    }
    // A generated, unencrypted wallet seals its PQ master to its initial
    // owner, not to the absent password wrapper. Read that authenticated
    // owner only while the seed and database are live. Never infer a master
    // for a restored or locked wallet.
    if (wallet_encrypted_ || !db_ || master_seed_.size()!=64) return std::nullopt;
    if (!sqlite3_get_autocommit(db_)) return loadOwnedPqMaster(master_seed_);
    IssuedAddressTransaction transaction(db_);
    auto initial=loadOwnedPqMaster(master_seed_);
    transaction.Commit();
    return initial;
}

std::vector<WalletManager::ShieldedIncomingViewingKey>
WalletManager::GetShieldedIncomingViewingKeys() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!shielded_incoming_viewing_keys_.empty()) {
        return shielded_incoming_viewing_keys_;
    }

    if (master_seed_.size() != 64) {
        return {};
    }

    std::vector<ShieldedIncomingViewingKey> ivks;
    try {
        constexpr uint32_t kShieldedScanAccounts = 4;
        for (uint32_t acct = 0; acct < kShieldedScanAccounts; ++acct) {
            auto keys = wallet::shielded::DeriveShieldedAccount(
                master_seed_.data(), master_seed_.size(), acct);
            ScopedShieldedAccountKeys keys_guard(keys);
            ivks.push_back(keys.ivk);
        }
    } catch (...) {
        ivks.clear();
    }
    return ivks;
}

std::vector<WalletManager::ShieldedOutgoingViewingKey>
WalletManager::GetShieldedOutgoingViewingKeys() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!shielded_outgoing_viewing_keys_.empty()) {
        return shielded_outgoing_viewing_keys_;
    }
    if (master_seed_.size() != 64) return {};

    std::vector<ShieldedOutgoingViewingKey> ovks;
    try {
        constexpr uint32_t kShieldedScanAccounts = 4;
        for (uint32_t acct = 0; acct < kShieldedScanAccounts; ++acct) {
            auto keys = wallet::shielded::DeriveShieldedAccount(
                master_seed_.data(), master_seed_.size(), acct);
            ScopedShieldedAccountKeys keys_guard(keys);
            ovks.push_back(keys.ovk);
        }
    } catch (...) {
        for (auto& ovk : ovks) OPENSSL_cleanse(ovk.data(), ovk.size());
        ovks.clear();
    }
    return ovks;
}

std::vector<WalletManager::ShieldedRecipientViewingAuthority>
WalletManager::GetShieldedRecipientViewingAuthorities() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!shielded_recipient_viewing_authorities_.empty()) {
        return shielded_recipient_viewing_authorities_;
    }
    if (master_seed_.size() != 64) return {};

    std::vector<ShieldedRecipientViewingAuthority> authorities;
    try {
        constexpr uint32_t kShieldedScanAccounts = 4;
        for (uint32_t acct = 0; acct < kShieldedScanAccounts; ++acct) {
            auto keys = wallet::shielded::DeriveShieldedAccount(
                master_seed_.data(), master_seed_.size(), acct);
            ScopedShieldedAccountKeys keys_guard(keys);
            authorities.push_back({keys.ivk, keys.ak, keys.nvk});
        }
    } catch (...) {
        for (auto& authority : authorities) {
            OPENSSL_cleanse(&authority, sizeof(authority));
        }
        authorities.clear();
    }
    return authorities;
}

std::string WalletManager::GetV7P2MRStorePath() const {
    if (current_.empty()) return {};
#ifdef FFI_WALLET_ONLY
    return dataDir_ + "/wallets/v7_p2mr_" + current_ + ".sqlite";
#else
    return dinero::wallet::Utf8String(dataDir_ / "wallets" / dinero::wallet::Utf8Path("v7_p2mr_" + current_ + ".sqlite"));
#endif
}

std::optional<WalletManager::V7Bip32Material>
WalletManager::DeriveV7Bip32Material(uint32_t account,
                                     uint32_t change,
                                     uint32_t address_index) const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (wallet_locked_ || master_seed_.empty()) {
        return std::nullopt;
    }
    try {
        // BIP32Deriver zeroizes its own state on destruction.
        BIP32Deriver deriver(master_seed_.data(), master_seed_.size());
        // Walk m/88'/1448'/account'/change/address_index per
        // V7_WALLET_SCHEMA.md §1. First three levels hardened.
        deriver.deriveHardened(dinero::consensus::PURPOSE_P2MR);
        deriver.deriveHardened(dinero::consensus::DINERO_COIN_TYPE);
        deriver.deriveHardened(account);
        deriver.deriveNormal(change);
        deriver.deriveNormal(address_index);

        struct Bytes {
            std::array<uint8_t,32> value{};
            ~Bytes() { OPENSSL_cleanse(value.data(),value.size()); }
        } priv{deriver.getPrivateKey()}, chain{deriver.getChainCode()};
        if (priv.value.size()!=32 || chain.value.size()!=32) return std::nullopt;
        V7Bip32Material out{};
        struct ClearMaterial { V7Bip32Material& value; ~ClearMaterial() {
            OPENSSL_cleanse(value.private_key.data(),value.private_key.size());
            OPENSSL_cleanse(value.chain_code.data(),value.chain_code.size());
        }} clear_out{out};
        std::memcpy(out.private_key.data(), priv.value.data(), out.private_key.size());
        std::memcpy(out.chain_code.data(), chain.value.data(), out.chain_code.size());
        return out;
    } catch (const std::exception& e) {
        WLOG_WARN(std::string("DeriveV7Bip32Material failed: ") + e.what());
        return std::nullopt;
    }
}

bool WalletManager::isWalletEncrypted() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    return getSetting("wallet_encrypted") == "1";
}

bool WalletManager::isWalletLocked() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!isWalletEncrypted()) {
        return false;
    }
    
    const_cast<WalletManager*>(this)->checkUnlockTimeout();
    return wallet_locked_;
}

bool WalletManager::setBirthdayHeight(int height) {
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "UPDATE wallet_meta SET birthday_height = ? WHERE id = 1";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        // Column might not exist yet on older wallets — try adding it
        exec(db_, "ALTER TABLE wallet_meta ADD COLUMN birthday_height INTEGER");
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            return false;
        }
    }
    sqlite3_bind_int(stmt, 1, height);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return false;
    WLOG_INFO("Birthday height set to " + std::to_string(height));
    return true;
}

int WalletManager::getBirthdayHeight() const {
    if (!db_) return -1;
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT birthday_height FROM wallet_meta WHERE id = 1";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return -1;
    }
    int height = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
        height = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return height;
}

// Balance calculation methods
WalletManager::Balance WalletManager::getBalance(const void* mempool_ptr) const {
    if (!db_ || current_wallet_id_ == -1) {
        WLOG_INFO("getBalance: No database or wallet not open");
        return Balance{};
    }
    auto legacy_read_lease = const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    legacy_read_lease->RequireLegacyTransparentFinancialReady();
    
    WLOG_INFO("getBalance: current_wallet_id=" + std::to_string(current_wallet_id_) + ", current_blockchain_height_=" + std::to_string(current_blockchain_height_));
    WLOG_INFO("getBalance: database pointer=" + std::to_string(reinterpret_cast<uintptr_t>(db_)));
    
    Balance balance;
    
    // Query utxos for balance calculation with dynamic coinbase maturity
    // Use positional parameters to avoid name/prefix mismatches
    sqlite3_stmt* stmt = nullptr;
    const char* sql = R"(
        WITH params(h, w) AS (VALUES (?1, ?2)),
        eligible AS (
          SELECT
            amount,
            is_coinbase,
            ((SELECT h FROM params) - height + 1) AS confs
          FROM utxos
          WHERE is_spent = 0
            AND wallet_id = (SELECT w FROM params)
        )
        SELECT
          COALESCE(SUM(CASE WHEN (confs >= 1)
                                AND (NOT is_coinbase OR confs >= 100)
                            THEN amount END), 0)                                  AS confirmed,
          COALESCE(SUM(CASE WHEN (confs < 1) THEN amount END), 0)                 AS unconfirmed,
          COALESCE(SUM(CASE WHEN is_coinbase AND confs BETWEEN 1 AND 99
                            THEN amount END), 0)                                   AS immature,
          COALESCE(SUM(CASE WHEN (confs >= 1)
                                AND (NOT is_coinbase OR confs >= 100)
                            THEN 1 END), 0)                                        AS spendable_utxo_count,
          COALESCE(SUM(CASE WHEN is_coinbase AND confs BETWEEN 1 AND 99
                            THEN 1 END), 0)                                        AS immature_utxo_count,
          COUNT(*)                                                                 AS total_utxo_count
        FROM eligible
    )";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        const std::string error = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        throw std::runtime_error("Wallet balance query prepare failed: " + error);
    }

    const auto fail = [&](const std::string& error) -> void {
        sqlite3_finalize(stmt);
        throw std::runtime_error("Wallet balance query failed: " + error);
    };

    // Assert parameter count to prevent binding bugs
    const int expected_params = 2;
    const int actual_params = sqlite3_bind_parameter_count(stmt);
    if (actual_params != expected_params) {
        fail("expected " + std::to_string(expected_params) +
             " parameters, got " + std::to_string(actual_params));
    }

    // Positional binds: ?1 = current_height, ?2 = active wallet_id
    rc = sqlite3_bind_int(stmt, 1, current_blockchain_height_);
    if (rc != SQLITE_OK) {
        fail("height bind failed: " + std::to_string(rc));
    }

    rc = sqlite3_bind_int(stmt, 2, current_wallet_id_);
    if (rc != SQLITE_OK) {
        fail("wallet bind failed: " + std::to_string(rc));
    }

    if ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        // Get raw values from SQLite
        double confirmed_raw = sqlite3_column_double(stmt, 0);
        double unconfirmed_raw = sqlite3_column_double(stmt, 1);
        double immature_raw = sqlite3_column_double(stmt, 2);
        int spendable_n = sqlite3_column_int(stmt, 3);
        int immature_n = sqlite3_column_int(stmt, 4);
        int total_n = sqlite3_column_int(stmt, 5);

        WLOG_INFO("getBalance row: conf=" + std::to_string(confirmed_raw) + 
                             " unconf=" + std::to_string(unconfirmed_raw) + 
                             " imm=" + std::to_string(immature_raw) + 
                             " sp=" + std::to_string(spendable_n) + 
                             " imm_n=" + std::to_string(immature_n) + 
                             " tot=" + std::to_string(total_n));

        // Convert from base units to DIN (divide by UNA_PER_DIN)
        balance.confirmed = confirmed_raw / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.unconfirmed = unconfirmed_raw / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.immature = immature_raw / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.spendable = balance.confirmed;
        balance.total = balance.confirmed + balance.unconfirmed + balance.immature;
        balance.utxo_count = total_n;
        balance.immature_utxo_count = immature_n;

        WLOG_INFO("getBalance result: confirmed=" + std::to_string(balance.confirmed) + 
                             " unconfirmed=" + std::to_string(balance.unconfirmed) + 
                             " immature=" + std::to_string(balance.immature) + 
                             " total=" + std::to_string(balance.total) + 
                             " utxo_count=" + std::to_string(balance.utxo_count));
    } else {
        fail("row unavailable: " + std::to_string(rc));
    }

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE)
        fail("query did not complete: " + std::to_string(rc));
    if (sqlite3_finalize(stmt) != SQLITE_OK)
        throw std::runtime_error("Wallet balance query finalize failed");
    return balance;
}

WalletManager::Balance WalletManager::getAddressBalance(const std::string& address, const void* mempool_ptr) const {
    if (!db_) {
        return Balance{};
    }
    auto legacy_read_lease = const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    legacy_read_lease->RequireLegacyTransparentFinancialReady();

    // Prefer scriptPubKey ownership matching when possible.
    // Address text can vary by network prefix while scriptPubKey is canonical.
    if (!address.empty()) {
        sqlite3_stmt* resolve_stmt = nullptr;
        const char* resolve_sql = R"(
            SELECT COALESCE(script_pubkey, '')
            FROM addresses
            WHERE address = ?1
            LIMIT 1
        )";

        int resolve_rc = sqlite3_prepare_v2(db_, resolve_sql, -1, &resolve_stmt, nullptr);
        if (resolve_rc == SQLITE_OK) {
            sqlite3_bind_text(resolve_stmt, 1, address.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(resolve_stmt) == SQLITE_ROW) {
                const char* script_pubkey = reinterpret_cast<const char*>(sqlite3_column_text(resolve_stmt, 0));
                if (script_pubkey && script_pubkey[0] != '\0') {
                    std::string script_pubkey_str(script_pubkey);
                    sqlite3_finalize(resolve_stmt);
                    return getScriptPubKeyBalance(script_pubkey_str, mempool_ptr);
                }
            }
            sqlite3_finalize(resolve_stmt);
        } else if (resolve_stmt) {
            sqlite3_finalize(resolve_stmt);
        }
    }

    Balance balance;
    
    sqlite3_stmt* stmt;
    const char* sql = R"(
        WITH params(h, w) AS (VALUES (?1, ?2)),
        eligible AS (
          SELECT
            amount,
            is_coinbase,
            ((SELECT h FROM params) - height + 1) AS confs
          FROM utxos
          WHERE wallet_id = (SELECT w FROM params)
            AND address = ?3
            AND is_spent = 0
        )
        SELECT
          COALESCE(SUM(CASE WHEN (confs >= 1)
                                AND (NOT is_coinbase OR confs >= 100)
                            THEN amount END), 0)                                  AS confirmed,
          COALESCE(SUM(CASE WHEN (confs < 1) THEN amount END), 0)                 AS unconfirmed,
          COALESCE(SUM(CASE WHEN is_coinbase AND confs BETWEEN 1 AND 99
                            THEN amount END), 0)                                   AS immature,
          COUNT(*)                                                                 AS utxo_count
        FROM eligible
    )";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getAddressBalance: prepare failed: " + std::string(sqlite3_errmsg(db_)));
        return balance;
    }

    // Assert parameter count to prevent binding bugs
    const int expected_params = 3;
    const int actual_params = sqlite3_bind_parameter_count(stmt);
    if (actual_params != expected_params) {
        WLOG_ERR("getAddressBalance: Expected " + std::to_string(expected_params) + 
                              " params, got " + std::to_string(actual_params) + 
                              ": " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }

    // Positional binds: ?1 = current_height, ?2 = active wallet_id, ?3 = address
    rc = sqlite3_bind_int(stmt, 1, current_blockchain_height_);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getAddressBalance: bind ?1 failed: " + std::to_string(rc) + 
                              " SQL: " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }

    rc = sqlite3_bind_int(stmt, 2, current_wallet_id_);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getAddressBalance: bind ?2 failed: " + std::to_string(rc) +
                              " SQL: " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }

    rc = sqlite3_bind_text(stmt, 3, address.c_str(), -1, SQLITE_STATIC);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getAddressBalance: bind ?3 failed: " + std::to_string(rc) + 
                              " SQL: " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }
    
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        // Convert from base units to DIN (divide by UNA_PER_DIN)
        balance.confirmed = sqlite3_column_double(stmt, 0) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.unconfirmed = sqlite3_column_double(stmt, 1) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.immature = sqlite3_column_double(stmt, 2) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.utxo_count = sqlite3_column_int(stmt, 3);
        balance.total = balance.confirmed + balance.unconfirmed + balance.immature;
        balance.spendable = balance.confirmed;
    }

    sqlite3_finalize(stmt);
    return balance;
}

WalletManager::Balance WalletManager::getScriptPubKeyBalance(const std::string& script_pubkey, const void* mempool_ptr) const {
    (void)mempool_ptr;
    if (!db_ || script_pubkey.empty()) {
        return Balance{};
    }
    auto legacy_read_lease = const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    legacy_read_lease->RequireLegacyTransparentFinancialReady();

    Balance balance;

    sqlite3_stmt* stmt = nullptr;
    const char* sql = R"(
        WITH params(h, w) AS (VALUES (?1, ?2)),
        eligible AS (
          SELECT
            amount,
            is_coinbase,
            ((SELECT h FROM params) - height + 1) AS confs
          FROM utxos
          WHERE wallet_id = (SELECT w FROM params)
            AND script_pubkey = ?3
            AND is_spent = 0
        )
        SELECT
          COALESCE(SUM(CASE WHEN (confs >= 1)
                                AND (NOT is_coinbase OR confs >= 100)
                            THEN amount END), 0)                                  AS confirmed,
          COALESCE(SUM(CASE WHEN (confs < 1) THEN amount END), 0)                 AS unconfirmed,
          COALESCE(SUM(CASE WHEN is_coinbase AND confs BETWEEN 1 AND 99
                            THEN amount END), 0)                                   AS immature,
          COUNT(*)                                                                 AS utxo_count
        FROM eligible
    )";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getScriptPubKeyBalance: prepare failed: " + std::string(sqlite3_errmsg(db_)));
        return balance;
    }

    const int expected_params = 3;
    const int actual_params = sqlite3_bind_parameter_count(stmt);
    if (actual_params != expected_params) {
        WLOG_ERR("getScriptPubKeyBalance: Expected " + std::to_string(expected_params) +
                 " params, got " + std::to_string(actual_params) +
                 ": " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }

    rc = sqlite3_bind_int(stmt, 1, current_blockchain_height_);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getScriptPubKeyBalance: bind ?1 failed: " + std::to_string(rc) +
                 " SQL: " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }

    rc = sqlite3_bind_int(stmt, 2, current_wallet_id_);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getScriptPubKeyBalance: bind ?2 failed: " + std::to_string(rc) +
                 " SQL: " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }

    rc = sqlite3_bind_text(stmt, 3, script_pubkey.c_str(), -1, SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getScriptPubKeyBalance: bind ?3 failed: " + std::to_string(rc) +
                 " SQL: " + std::string(sqlite3_sql(stmt)));
        sqlite3_finalize(stmt);
        return balance;
    }

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        balance.confirmed = sqlite3_column_double(stmt, 0) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.unconfirmed = sqlite3_column_double(stmt, 1) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.immature = sqlite3_column_double(stmt, 2) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        balance.utxo_count = sqlite3_column_int(stmt, 3);
        balance.total = balance.confirmed + balance.unconfirmed + balance.immature;
        balance.spendable = balance.confirmed;
    }

    sqlite3_finalize(stmt);
    return balance;
}

// Transaction history methods - uses wallet transaction table with real data
std::set<std::string> WalletManager::ExpiredTransactions(sqlite3* db, bool private_ones) {
    std::set<std::string> result;
    if (!tableExists(db, "orchard_expired_v1")) return result;
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, private_ones ? "SELECT txid FROM orchard_expired_v1 WHERE txid<>''"
            : "SELECT txid FROM orchard_expired_v1 WHERE txid<>'' AND account<0", -1, &raw, nullptr) != SQLITE_OK)
        throw std::runtime_error("Expired payment record unavailable");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> rows(raw, sqlite3_finalize);
    int rc;
    while ((rc = sqlite3_step(raw)) == SQLITE_ROW)
        result.emplace(reinterpret_cast<const char*>(sqlite3_column_text(raw, 0)));
    if (rc != SQLITE_DONE) throw std::runtime_error("Expired payment record unreadable");
    return result;
}

bool WalletManager::HasUnminedOutgoing(sqlite3* db, std::optional<int> wallet_id) {
    const auto expired = ExpiredTransactions(db);
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT txid FROM transactions WHERE height=0 AND category IN ('send','shield','unshield')"
            " AND (?1 IS NULL OR wallet_id=?1)", -1, &raw, nullptr) != SQLITE_OK)
        throw std::runtime_error("Outgoing payment record unavailable");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> rows(raw, sqlite3_finalize);
    if (wallet_id && sqlite3_bind_int(raw, 1, *wallet_id) != SQLITE_OK)
        throw std::runtime_error("Outgoing payment record unavailable");
    int rc;
    while ((rc = sqlite3_step(raw)) == SQLITE_ROW) {
        const auto* txid = reinterpret_cast<const char*>(sqlite3_column_text(raw, 0));
        if (!txid || !expired.contains(txid)) return true;
    }
    if (rc != SQLITE_DONE) throw std::runtime_error("Outgoing payment record unreadable");
    return false;
}

std::vector<WalletManager::TransactionInfo> WalletManager::getTransactionHistory(int limit, int offset, bool without_mined) const {
    std::vector<TransactionInfo> history;
    
    if (!db_ || current_wallet_id_ == -1) {
        return history;
    }
    auto legacy_read_lease = const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    legacy_read_lease->RequireLegacyTransparentFinancialReady();
    
    sqlite3_stmt* stmt;
    // Per-wallet database: no wallet_id filtering needed
    const char* sql = R"(
        SELECT
            t.txid,
            t.address,
            t.amount,
            t.confirmations,
            t.category,
            t.time,
            COALESCE(t.label, COALESCE(a.label, '')) as label,
            t.is_coinbase,
            t.height
        FROM transactions t
        LEFT JOIN addresses a ON t.address = a.address
        WHERE ?3 = 0 OR (t.is_coinbase = 0 AND
            lower(t.category) NOT IN ('generate', 'mining', 'coinbase', 'immature'))
        ORDER BY t.time DESC, t.confirmations DESC
        LIMIT ?1 OFFSET ?2
    )";

    const auto expired = ExpiredTransactions(db_);
    if (!SqlLog::prepare(&stmt, db_, sql, "tx-history-get-real"))
        throw std::runtime_error("Transaction history query unavailable");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    if (sqlite3_bind_int(stmt, 1, limit) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 2, offset) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 3, without_mined ? 1 : 0) != SQLITE_OK)
        throw std::runtime_error("Transaction history query parameters unavailable");

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        TransactionInfo tx;
        tx.txid = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        tx.address = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        tx.amount = sqlite3_column_double(stmt, 2);
        tx.confirmations = sqlite3_column_int(stmt, 3);
        tx.category = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        tx.time = sqlite3_column_int64(stmt, 5);
        tx.label = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        tx.is_coinbase = sqlite3_column_int(stmt, 7) != 0;
        tx.height = static_cast<uint32_t>(sqlite3_column_int(stmt, 8));
        tx.expired = tx.height == 0 && expired.contains(tx.txid);
        
        history.push_back(tx);
    }
    
    if (rc != SQLITE_DONE)
        throw std::runtime_error("Transaction history query failed: " + std::string(sqlite3_errmsg(db_)));
    return history;
}

std::vector<WalletManager::TransactionInfo> WalletManager::getAddressHistory(const std::string& address, int limit) const {
    std::vector<TransactionInfo> history;
    
    if (!db_) {
        return history;
    }
    
    sqlite3_stmt* stmt;
    const char* sql = R"(
        SELECT 
            txid,
            address,
            amount,
            confirmations,
            category,
            time,
            '' as label,
            is_coinbase,
            height
        FROM transactions
        WHERE address = ?
        ORDER BY time DESC, confirmations DESC
        LIMIT ?
    )";
    
    if (!SqlLog::prepare(&stmt, db_, sql, "address-history-get")) {
        return history;
    }
    
    sqlite3_bind_text(stmt, 1, address.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, limit);
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        TransactionInfo tx;
        tx.txid = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        tx.address = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        tx.amount = sqlite3_column_double(stmt, 2);
        tx.confirmations = sqlite3_column_int(stmt, 3);
        tx.category = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        tx.time = sqlite3_column_int64(stmt, 5);
        tx.label = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        tx.is_coinbase = sqlite3_column_int(stmt, 7) != 0;
        tx.height = static_cast<uint32_t>(sqlite3_column_int(stmt, 8));
        
        history.push_back(tx);
    }
    
    sqlite3_finalize(stmt);
    return history;
}

// Helper: Extract address from scriptPubKey
std::string WalletManager::extractAddressFromScript(const std::vector<uint8_t>& scriptPubKey) const {
    // Handle different script types
    if (scriptPubKey.empty()) {
        return "";
    }

    const std::string hrp = Params().hrp;

    // P2WPKH: OP_0 PUSH20 <20-byte-pubkey-hash>
    if (scriptPubKey.size() == 22 &&
        scriptPubKey[0] == 0x00 &&
        scriptPubKey[1] == 0x14) {
        // Extract 20-byte pubkey hash
        std::vector<uint8_t> pubkey_hash(scriptPubKey.begin() + 2, scriptPubKey.end());

        // Encode as Bech32 P2WPKH address (witness v0, 20 bytes)
        return bech32::Encode(hrp, 0, pubkey_hash);
    }

    // P2WSH: OP_0 PUSH32 <32-byte-script-hash>
    if (scriptPubKey.size() == 34 &&
        scriptPubKey[0] == 0x00 &&
        scriptPubKey[1] == 0x20) {
        // Extract 32-byte script hash
        std::vector<uint8_t> script_hash(scriptPubKey.begin() + 2, scriptPubKey.end());

        // Encode as Bech32 P2WSH address (witness v0, 32 bytes)
        return bech32::Encode(hrp, 0, script_hash);
    }

    // P2TR (Taproot): OP_1 PUSH32 <32-byte-witness-program>
    if (scriptPubKey.size() == 34 &&
        scriptPubKey[0] == 0x51 &&
        scriptPubKey[1] == 0x20) {
        // Extract 32-byte witness program
        std::vector<uint8_t> witness_program(scriptPubKey.begin() + 2, scriptPubKey.end());

        // Encode as Bech32m Taproot address (witness v1, 32 bytes)
        return bech32::Encode(hrp, 1, witness_program, bech32::Encoding::BECH32M);
    }

    // P2MR: OP_3 PUSH32 <merkle root>, using the same codec as live receipts.
    if (scriptPubKey.size() == 34 && scriptPubKey[0] == 0x53 && scriptPubKey[1] == 0x20) {
        return wallet::EncodeP2MRAddress(hrp, std::vector<uint8_t>(scriptPubKey.begin()+2, scriptPubKey.end()));
    }

    // Unknown or legacy script type - return empty string
    // Could add P2PKH, P2SH support here if needed
    return "";
}

// Encryption helper methods
std::string WalletManager::deriveKey(const std::string& passphrase, const std::string& salt) const {
    // PBKDF2-HMAC-SHA512 with 210 000 iterations (OWASP 2023 minimum for SHA-512)
    constexpr uint32_t ITERATIONS = 210000;
    uint8_t derived[64];
    dinero::crypto::PBKDF2_HMAC_SHA512(
        reinterpret_cast<const uint8_t*>(passphrase.data()), passphrase.size(),
        reinterpret_cast<const uint8_t*>(salt.data()), salt.size(),
        ITERATIONS,
        derived, 32
    );

    std::string result(reinterpret_cast<char*>(derived), 32);
    OPENSSL_cleanse(derived, sizeof(derived));
    return result;
}

std::string WalletManager::deriveKeyLegacy(const std::string& passphrase, const std::string& salt) const {
    // Pre-v0.4.0 key derivation: single-pass HMAC-SHA512
    // Kept for backward compatibility with wallets encrypted before the PBKDF2 migration
    uint8_t hash[64];
    hmac_sha512(reinterpret_cast<const uint8_t*>(salt.data()), salt.size(),
                reinterpret_cast<const uint8_t*>(passphrase.data()), passphrase.size(),
                hash);
    std::string result(reinterpret_cast<char*>(hash), 32);
    OPENSSL_cleanse(hash, sizeof(hash));
    return result;
}

std::string WalletManager::encryptData(const std::string& data, const std::string& key) const {
    // Use AES-256-GCM encryption with random nonce

    // Validate key size (must be 32 bytes)
    if (key.size() != 32) {
        throw std::runtime_error("Encryption key must be exactly 32 bytes");
    }

    // Generate random 12-byte nonce for AES-GCM
    std::vector<uint8_t> nonce(12);
    if (RAND_bytes(nonce.data(), nonce.size()) != 1) {
        throw std::runtime_error("Failed to generate random nonce");
    }

    // Convert key from string to array
    std::array<uint8_t, 32> key_array;
    std::memcpy(key_array.data(), key.data(), 32);

    // Convert plaintext to vector
    std::vector<uint8_t> plaintext(data.begin(), data.end());

    // Encrypt using AES-256-GCM
    std::vector<uint8_t> ciphertext = crypto::encryptAesGcm(plaintext, key_array, nonce);

    // Format: nonce (12 bytes) + ciphertext + tag (16 bytes)
    // Prepend nonce to ciphertext so we can extract it during decryption
    std::vector<uint8_t> result;
    result.reserve(nonce.size() + ciphertext.size());
    result.insert(result.end(), nonce.begin(), nonce.end());
    result.insert(result.end(), ciphertext.begin(), ciphertext.end());

    // Convert to string
    return std::string(result.begin(), result.end());
}

std::string WalletManager::decryptData(const std::string& encryptedData, const std::string& key) const {
    // Use AES-256-GCM decryption with nonce extracted from encrypted data

    // Validate key size (must be 32 bytes)
    if (key.size() != 32) {
        throw std::runtime_error("Decryption key must be exactly 32 bytes");
    }

    // Validate encrypted data size (must be at least nonce + tag = 12 + 16 = 28 bytes)
    if (encryptedData.size() < 28) {
        throw std::runtime_error("Encrypted data too short (corrupted)");
    }

    // Extract nonce (first 12 bytes)
    std::vector<uint8_t> nonce(encryptedData.begin(), encryptedData.begin() + 12);

    // Extract ciphertext + tag (remaining bytes)
    std::vector<uint8_t> ciphertext(encryptedData.begin() + 12, encryptedData.end());

    // Convert key from string to array
    std::array<uint8_t, 32> key_array;
    std::memcpy(key_array.data(), key.data(), 32);

    // Decrypt using AES-256-GCM
    std::vector<uint8_t> plaintext = crypto::decryptAesGcm(ciphertext, key_array, nonce);

    // Convert to string
    return std::string(plaintext.begin(), plaintext.end());
}

void WalletManager::checkUnlockTimeout() {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (unlock_timeout_ > 0 && unlock_time_ > 0) {
        int64_t currentTime = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        
        if (currentTime - unlock_time_ >= unlock_timeout_) {
            if (recovery_seeds_) throw std::logic_error("Wallet recovery key is pinned");
            wallet_locked_ = true;
            secureClearString(encryption_key_);
            clearPrivateKeyCache();
            secureClearBytes(master_seed_);
            OPENSSL_cleanse(pq_master_key_.data(), pq_master_key_.size());
            pq_master_key_loaded_ = false;
            unlock_timeout_ = 0;
            unlock_time_ = 0;
            ClearDecryptedViews();
            WLOG_INFO("Wallet automatically locked due to timeout");
        }
    }
}

// UTXO management for PSBT creation
std::vector<WalletManager::WalletUTXO> WalletManager::listUnspentUTXOs(
    int min_confirmations, int max_confirmations, const wallet::IWalletMempoolView* mempool) const {
    auto lease = const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    lease->RequireLegacyTransparentFinancialReady();
    if (!db_ || current_wallet_id_ <= 0)
        throw std::runtime_error("Wallet UTXO inventory unavailable");
    if (min_confirmations < 0 || max_confirmations < min_confirmations)
        throw std::runtime_error("Wallet UTXO confirmation range invalid");
    const auto checked = [this](int actual, int expected) {
        if (actual != expected)
            throw std::runtime_error("Wallet UTXO read failed: " + std::string(sqlite3_errmsg(db_)));
    };
    const auto prepare = [this, &checked](const char* sql) {
        sqlite3_stmt* raw = nullptr;
        const int rc = sqlite3_prepare_v2(db_, sql, -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
        checked(rc, SQLITE_OK);
        return statement;
    };
    const auto text = [](sqlite3_stmt* row, int column, bool nullable) {
        const int type = sqlite3_column_type(row, column);
        if (nullable && type == SQLITE_NULL) return std::string{};
        if (type != SQLITE_TEXT) throw std::runtime_error("Wallet UTXO text type invalid");
        const int size = sqlite3_column_bytes(row, column);
        const auto* data = static_cast<const char*>(sqlite3_column_blob(row, column));
        if (size < 0 || (size > 0 && (!data || std::memchr(data, 0, size))))
            throw std::runtime_error("Wallet UTXO text encoding invalid");
        return size ? std::string(data, size) : std::string{};
    };
    const auto number = [](sqlite3_stmt* row, int column, int64_t maximum) {
        if (sqlite3_column_type(row, column) != SQLITE_INTEGER)
            throw std::runtime_error("Wallet UTXO integer type invalid");
        const int64_t value = sqlite3_column_int64(row, column);
        if (value < 0 || value > maximum) throw std::runtime_error("Wallet UTXO integer out of range");
        return value;
    };
    const auto hex = [](const std::string& value) {
        return value.size() % 2 == 0 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        });
    };

    // Legacy schemas may lack this column. Only a completed schema read proves
    // absence; access errors do not silently classify anchored coins as spent.
    bool has_anchor = false;
    {
        auto schema = prepare("PRAGMA table_info(utxos)");
        int rc; size_t columns = 0;
        while ((rc = sqlite3_step(schema.get())) == SQLITE_ROW) {
            ++columns;
            const auto name = text(schema.get(), 1, false);
            has_anchor = has_anchor || name == "snapshot_anchored";
        }
        checked(rc, SQLITE_DONE);
        if (columns == 0) throw std::runtime_error("Wallet UTXO schema unavailable");
    }

    // Preserve existing recognition/path selection. It is not an authenticated
    // key-ownership certificate; canonical funding validation remains separate.
    std::string sql = R"(
        SELECT u.txid, u.vout, u.address, u.amount, u.script_pubkey, u.height, u.is_coinbase, u.is_spent,
               COALESCE(adp.derivation_path,
                        CASE WHEN a.type IS NOT NULL THEN
                            'm/' || CASE WHEN a.type = 'p2tr' THEN '86' ELSE '84' END ||
                            '''/' || ?1 || '''/' || COALESCE(a.account, 0) || '''/' ||
                            COALESCE(a.change, 0) || '/' || COALESCE(a.idx, 0)
                        END,
                        ws.path)
               AS derivation_path
        FROM utxos u
        LEFT JOIN address_derivation_paths adp ON u.script_pubkey = adp.script_pubkey
        LEFT JOIN addresses a ON u.script_pubkey = a.script_pubkey
        LEFT JOIN watch_scripts ws ON lower(hex(ws.script_pubkey)) = u.script_pubkey
        WHERE u.is_spent = 0
          AND u.wallet_id = ?2
        ORDER BY u.amount DESC
    )";
    const std::string path_column = "AS derivation_path";
    const auto column_at = sql.find(path_column);
    if (column_at == std::string::npos) throw std::logic_error("Wallet UTXO query malformed");
    sql.replace(column_at, path_column.size(), path_column +
        (has_anchor ? ", u.snapshot_anchored" : ", 0"));
    auto statement = prepare(sql.c_str());
    sqlite3_stmt* stmt = statement.get();
    checked(sqlite3_bind_int(stmt, 1, static_cast<int>(dinero::consensus::DINERO_COIN_TYPE)), SQLITE_OK);
    checked(sqlite3_bind_int(stmt, 2, current_wallet_id_), SQLITE_OK);
    std::vector<WalletUTXO> utxos;
    const uint32_t wallet_height = getBlockchainHeight();
    std::set<std::pair<std::string, uint32_t>> observed;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        WalletUTXO utxo{};
        utxo.txid = text(stmt, 0, false);
        if (utxo.txid.size() != 64 || !hex(utxo.txid))
            throw std::runtime_error("Wallet UTXO transaction ID invalid");
        utxo.vout = static_cast<uint32_t>(number(stmt, 1, UINT32_MAX));
        // An empty display address remains an owned exact script, not absence.
        utxo.address = text(stmt, 2, false);
        utxo.amount_una = static_cast<uint64_t>(number(stmt, 3, INT64_MAX));
        utxo.amount_din = static_cast<double>(utxo.amount_una) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        utxo.script_pubkey = text(stmt, 4, false);
        if (!hex(utxo.script_pubkey)) throw std::runtime_error("Wallet UTXO script encoding invalid");
        utxo.height = static_cast<uint32_t>(number(stmt, 5, UINT32_MAX));
        utxo.is_coinbase = number(stmt, 6, 1) != 0;
        utxo.is_spent = number(stmt, 7, 1) != 0;
        if (utxo.is_spent) throw std::runtime_error("Wallet UTXO selection changed");
        utxo.derivation_path = text(stmt, 8, true);
        const bool anchored = number(stmt, 9, 1) != 0;
        if (!observed.emplace(uint256::FromHexUnsafe(utxo.txid).GetHex(), utxo.vout).second)
            throw std::runtime_error("Wallet UTXO recognition metadata ambiguous");
        utxo.confirmations = utxo.height > 0 && wallet_height >= utxo.height
            ? static_cast<int>(std::min<uint64_t>(uint64_t(wallet_height) - utxo.height + 1,
                                                std::numeric_limits<int>::max())) : 0;
        utxo.is_mature = !utxo.is_coinbase || utxo.confirmations >= 100;
        if (utxo.is_coinbase && !utxo.is_mature) continue;
        utxo.spendable = utxo.is_mature && utxo.confirmations >= min_confirmations &&
                         utxo.confirmations <= max_confirmations;
        // The index owner must still be pinned by the service caller. Existing
        // index/mempool filtering is retained; this is not a canonical snapshot.
        if (utxo_index_) {
            const TxId id(uint256::FromHexUnsafe(utxo.txid));
            const auto coin = utxo_index_->GetUTXO(id, utxo.vout);
            if (!coin) {
                if (!anchored) continue;
            } else {
                utxo.is_confidential = coin->is_confidential;
            }
        }
        if (mempool && mempool->IsOutputSpent(
                OutPoint(TxId(uint256::FromHexUnsafe(utxo.txid)), utxo.vout))) continue;
        if (utxo.amount_una > 0) utxos.push_back(std::move(utxo));
    }
    checked(rc, SQLITE_DONE);
    // A discovered snapshot candidate is deliberately outside the ordinary
    // coin/index tables. Never give it confirmations or spendability from the
    // selected display height. Only a later current-source reservation may
    // authenticate it; this reader does not promote or repair anything.
    for(auto candidate:ReadSnapshotCandidatesOwned()){
        auto ordinary=prepare("SELECT amount,script_pubkey,height,is_coinbase,is_spent FROM utxos WHERE wallet_id=? AND txid=? AND vout=?");
        checked(sqlite3_bind_int(ordinary.get(),1,current_wallet_id_),SQLITE_OK);
        checked(sqlite3_bind_text(ordinary.get(),2,candidate.txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        checked(sqlite3_bind_int64(ordinary.get(),3,candidate.vout),SQLITE_OK);
        const int found=sqlite3_step(ordinary.get());
        if(found==SQLITE_ROW){
            if(uint64_t(number(ordinary.get(),0,INT64_MAX))!=candidate.amount_una||
                text(ordinary.get(),1,false)!=candidate.script_pubkey||
                uint32_t(number(ordinary.get(),2,UINT32_MAX))!=candidate.height||
                (number(ordinary.get(),3,1)!=0)!=candidate.is_coinbase)
                throw std::runtime_error("Snapshot candidate conflicts with existing wallet coin");
            (void)number(ordinary.get(),4,1);checked(sqlite3_step(ordinary.get()),SQLITE_DONE);
            continue; // Also preserve an ordinary spent row; never resurrect it.
        }
        checked(found,SQLITE_DONE);
        if(mempool&&mempool->IsOutputSpent(OutPoint(TxId(uint256::FromHexUnsafe(candidate.txid)),candidate.vout)))continue;
        utxos.push_back(std::move(candidate));
    }
    return utxos;
}

std::vector<WalletManager::WalletUTXO> WalletManager::getUTXOsForAddress(const std::string& address, int min_confirmations) const {
    std::vector<WalletManager::WalletUTXO> utxos;
    
    if (!db_ || address.empty()) {
        return utxos;
    }
    
    sqlite3_stmt* stmt;
    const char* sql = R"(
        SELECT txid, address, amount, confirmations, category, label, time, is_coinbase
        FROM transactions 
        WHERE address = ? 
        AND category IN ('generate', 'mining', 'coinbase', 'receive')
        AND confirmations >= ?
        AND wallet_id = ?
        ORDER BY confirmations DESC, amount DESC
    )";
    
    if (!SqlLog::prepare(&stmt, db_, sql, "get-address-utxos-with-maturity")) {
        return utxos;
    }
    
    sqlite3_bind_text(stmt, 1, address.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, min_confirmations);
    sqlite3_bind_int(stmt, 3, current_wallet_id_);
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        WalletManager::WalletUTXO utxo;
        
        const char* txid = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const char* addr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        double amount = sqlite3_column_double(stmt, 2);
        int confirmations = sqlite3_column_int(stmt, 3);
        const char* category = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        const char* label = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        bool is_coinbase = sqlite3_column_int(stmt, 7) != 0;
        
        if (txid && addr && category) {
            utxo.txid = txid;
            utxo.vout = 0;
            utxo.amount_din = amount;
            utxo.amount_una = static_cast<uint64_t>(amount * 1000000);
            utxo.address = addr;
            utxo.confirmations = confirmations;
            utxo.height = current_blockchain_height_ > confirmations ? 
                         current_blockchain_height_ - confirmations + 1 : 0;
            utxo.is_coinbase = is_coinbase;
            utxo.label = label ? label : "";
            
            // Check coinbase maturity
            if (is_coinbase) {
                utxo.is_mature = dinero::CoinbaseMaturity::isCoinbaseMature(utxo.height, current_blockchain_height_);
                utxo.spendable = confirmations >= min_confirmations && utxo.is_mature && amount > 0;
            } else {
                utxo.is_mature = true;
                utxo.spendable = confirmations >= min_confirmations && amount > 0;
            }
            
            if (utxo.amount_una > 0) {
                utxos.push_back(utxo);
            }
        }
    }
    
    sqlite3_finalize(stmt);
    return utxos;
}

// ═══════════════════════════════════════════════════════════════
// Phase 35: UTXO Locking (wallet.lockunspent)
// ═══════════════════════════════════════════════════════════════

bool WalletManager::lockUTXO(const std::string& txid, uint32_t vout) {
    auto lease=AcquireDatabaseLease();
    std::string outpoint = txid + ":" + std::to_string(vout);
    locked_utxos_.insert(outpoint);
    return true;
}

bool WalletManager::unlockUTXO(const std::string& txid, uint32_t vout) {
    auto lease=AcquireDatabaseLease();
    for(const auto& p:getPendingPayments())for(const auto& in:p.inputs)
        if(in.txid==txid && in.vout==vout)return false;
    std::string outpoint = txid + ":" + std::to_string(vout);
    auto it = locked_utxos_.find(outpoint);
    if (it != locked_utxos_.end()) {
        locked_utxos_.erase(it);
        return true;
    }
    return false;  // Was not locked
}

bool WalletManager::isUTXOLocked(const std::string& txid, uint32_t vout) const {
    auto lease=const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    const auto records=getPendingPayments(); // Authenticate even if a manual lock matches.
    for(const auto& p:records)for(const auto& in:p.inputs)
        if(in.txid==txid && in.vout==vout)return true;
    return locked_utxos_.count(txid+":"+std::to_string(vout))!=0;
}

std::vector<std::string> WalletManager::getLockedUTXOs() const {
    auto lease=const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    auto result=locked_utxos_;
    for(const auto& p:getPendingPayments())for(const auto& in:p.inputs)
        result.insert(in.txid+":"+std::to_string(in.vout));
    return {result.begin(),result.end()};
}

size_t WalletManager::unlockAllUTXOs() {
    auto lease=AcquireDatabaseLease();
    (void)getPendingPayments(); // Refuse unavailable ownership; never release payment reservations.
    const auto count=locked_utxos_.size();locked_utxos_.clear();return count;
}

WalletManager::BalanceSummary WalletManager::getBalanceSummary(const std::string& expected_wallet,
        const std::set<std::string>& held) const {
    auto& self = const_cast<WalletManager&>(*this);
    auto lease = self.AcquireDatabaseLease();
    lease->RequireLegacyTransparentFinancialReady();
    if (!db_ || current_wallet_id_ < 0 ||
        (!expected_wallet.empty() && lease->WalletName() != expected_wallet))
        throw std::runtime_error("Balance wallet ownership unavailable");
    IssuedAddressTransaction transaction(db_);
    auto result=ReadBalanceSummaryInTransaction(*lease,getBlockchainHeight(),held);
    transaction.Commit();
    return result;
}

WalletManager::BalanceSummary WalletManager::ReadBalanceSummaryInTransaction(DatabaseLease& lease,int64_t tip,
        const std::set<std::string>& additional_reservations,const RecoverySeed* existing_seed) const {
    auto& self=const_cast<WalletManager&>(*this);
    if(!db_||lease.Database()!=db_||sqlite3_get_autocommit(db_)||tip<0||tip>UINT32_MAX)
        throw std::runtime_error("Balance transaction ownership unavailable");
    BalanceSummary result;
    result.wallet_name = lease.WalletName();
    auto locks = locked_utxos_;
    locks.insert(additional_reservations.begin(),additional_reservations.end());
    std::unique_ptr<RecoverySeed> pin;
    const bool installed = PaymentColumn(db_);
    self.checkUnlockTimeout();
    if (installed && wallet_locked_) {
        result.reservations = ReservationStatus::UnlockRequired;
    } else if (installed) {
        if(!existing_seed){pin=lease.CopyRecoverySeed(lease.Session());existing_seed=pin.get();}
        // Reuse the caller's SAME real pin, authenticating its lease/thread/
        // session/SQL owner. Never recursively acquire or weaken seed ownership.
        for (const auto& payment : lease.ReadPendingPaymentsInTransaction(*existing_seed))
            for (const auto& input : payment.inputs)
                locks.insert(input.txid + ":" + std::to_string(input.vout));
        result.reservations = ReservationStatus::Authenticated;
    }
    // Caller supplies either the ordinary observed height or a genuinely held
    // current-source height. This helper never acquires selected-chain locks.
    uint64_t confirmed = 0, unconfirmed = 0, immature = 0, locked = 0, locked_confirmed = 0;
    std::map<std::string, uint64_t> available_by_script;
    IssuedStatement query(db_, "SELECT txid,vout,amount,height,is_coinbase,is_spent,script_pubkey "
                               "FROM utxos WHERE wallet_id=? ORDER BY txid,vout");
    query.Int(1, current_wallet_id_);
    int rc;
    while ((rc = sqlite3_step(query.value.get())) == SQLITE_ROW) {
        auto* q = query.value.get();
        for (int col : {1, 2, 3, 4, 5})
            if (sqlite3_column_type(q, col) != SQLITE_INTEGER)
                throw std::runtime_error("Balance coin integer malformed");
        const auto index = sqlite3_column_int64(q, 1), amount = sqlite3_column_int64(q, 2);
        const auto height = sqlite3_column_int64(q, 3), coinbase = sqlite3_column_int64(q, 4);
        const auto spent = sqlite3_column_int64(q, 5);
        if (index < 0 || index > UINT32_MAX || amount < 0 || height < -1 || height > UINT32_MAX ||
            (coinbase != 0 && coinbase != 1) || (spent != 0 && spent != 1))
            throw std::runtime_error("Balance coin range malformed");
        const auto text = [&](int col) {
            if (sqlite3_column_type(q, col) != SQLITE_TEXT)
                throw std::runtime_error("Balance coin text malformed");
            const auto* bytes = static_cast<const char*>(sqlite3_column_blob(q, col));
            const int size = sqlite3_column_bytes(q, col);
            if (!bytes || size <= 0) throw std::runtime_error("Balance coin text missing");
            return std::string(bytes, size);
        };
        const auto txid = text(0), script = text(6);
        std::vector<uint8_t> decoded_txid, decoded_script;
        if (txid.size() != 64 || !util::unhex(txid, decoded_txid) ||
            txid != util::hex(decoded_txid) ||
            !util::unhex(script, decoded_script) || decoded_script.empty())
            throw std::runtime_error("Balance coin encoding malformed");
        if (spent) continue;
        if (result.balance.utxo_count == INT_MAX) throw std::runtime_error("Balance coin count exceeded");
        ++result.balance.utxo_count;
        const uint64_t value = static_cast<uint64_t>(amount);
        const int64_t confirmations = height > 0 ? tip - height + 1 : 0;
        const bool eligible = confirmations >= 1 && (!coinbase || confirmations >= 100);
        if (confirmations < 1) unconfirmed = PaymentSum(unconfirmed, value);
        else if (!eligible) {
            immature = PaymentSum(immature, value);
            ++result.balance.immature_utxo_count;
        } else {
            confirmed = PaymentSum(confirmed, value);
            if (decoded_script.size() == 34 && decoded_script[0] == 0x53 && decoded_script[1] == 0x20)
                result.pq_confirmed_una = PaymentSum(result.pq_confirmed_una, value);
        }
        auto& script_available = available_by_script[util::hex(decoded_script)];
        const bool reserved = locks.count(txid + ":" + std::to_string(index)) != 0;
        if (eligible && !reserved) script_available = PaymentSum(script_available, value);
        if (reserved) {
            locked = PaymentSum(locked, value);
            if (eligible) locked_confirmed = PaymentSum(locked_confirmed, value);
        }
    }
    IssuanceCheck(db_, rc, SQLITE_DONE);
    const auto total = PaymentSum(PaymentSum(confirmed, unconfirmed), immature);
    result.balance.confirmed = static_cast<double>(confirmed) / 1e8;
    result.balance.unconfirmed = static_cast<double>(unconfirmed) / 1e8;
    result.balance.immature = static_cast<double>(immature) / 1e8;
    result.balance.total = static_cast<double>(total) / 1e8;
    // Consumers must use the optional value; never turn unknown reservations into zero locks.
    if (result.reservations != ReservationStatus::UnlockRequired) {
        for (const auto& [script, value] : available_by_script)
            result.available_by_script.emplace(script, static_cast<double>(value) / 1e8);
        result.locked = static_cast<double>(locked) / 1e8;
        result.available_confirmed = static_cast<double>(confirmed - locked_confirmed) / 1e8;
        result.unavailable_confirmed_and_immature = static_cast<double>(PaymentSum(immature, locked_confirmed)) / 1e8;
    }
    return result;
}

double WalletManager::getLockedBalance() const {
    auto& self=const_cast<WalletManager&>(*this);auto lease=self.AcquireDatabaseLease();
    lease->RequireLegacyTransparentFinancialReady();
    if(!db_)return 0.0;
    IssuedAddressTransaction transaction(db_);auto locks=locked_utxos_;
    if(PaymentColumn(db_)) {
        auto pin=lease->CopyRecoverySeed(lease->Session());
        for(const auto& p:ReadPendingPaymentsOwned(pin->Bytes()))for(const auto& in:p.inputs)
            locks.insert(in.txid+":"+std::to_string(in.vout));
    }
    uint64_t amount=0;
    for(const auto& outpoint:locks) {
        const auto colon=outpoint.find(':');
        if(colon==std::string::npos)throw std::runtime_error("Locked outpoint malformed");
        const auto index=std::stoull(outpoint.substr(colon+1));
        if(index>UINT32_MAX)throw std::runtime_error("Locked outpoint range invalid");
        IssuedStatement q(db_,"SELECT amount,is_spent FROM utxos WHERE wallet_id=? AND txid=? AND vout=?");
        q.Int(1,current_wallet_id_);q.Text(2,outpoint.substr(0,colon));q.Int(3,int64_t(index));
        const int rc=sqlite3_step(q.value.get());if(rc==SQLITE_DONE)continue;
        IssuanceCheck(db_,rc,SQLITE_ROW);
        if(sqlite3_column_type(q.value.get(),0)!=SQLITE_INTEGER || sqlite3_column_int64(q.value.get(),0)<0 ||
           sqlite3_column_type(q.value.get(),1)!=SQLITE_INTEGER ||
           (sqlite3_column_int64(q.value.get(),1)!=0 && sqlite3_column_int64(q.value.get(),1)!=1))
            throw std::runtime_error("Locked coin malformed");
        if(sqlite3_column_int64(q.value.get(),1)==0)amount=PaymentSum(amount,uint64_t(sqlite3_column_int64(q.value.get(),0)));
        q.Done();
    }
    transaction.Commit();return static_cast<double>(amount)/1e8;
}

// Phase 35.4: Transaction Abandonment
bool WalletManager::abandonTransaction(const std::string& txid) {
    auto lease=AcquireDatabaseLease();
    for(const auto& p:getPendingPayments())if(p.txid==txid)return false;
    if (!db_) {
        return false;
    }

    // Check if transaction exists in wallet
    sqlite3_stmt* stmt;
    const char* check_sql = "SELECT confirmations FROM transactions WHERE txid = ?";

    if (!SqlLog::prepare(&stmt, db_, check_sql, "check-tx-for-abandon")) {
        return false;
    }

    sqlite3_bind_text(stmt, 1, txid.c_str(), -1, SQLITE_STATIC);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return false;  // Transaction not found
    }

    int confirmations = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    // Cannot abandon confirmed transactions
    if (confirmations > 0) {
        return false;
    }

    // Mark as abandoned
    abandoned_transactions_.insert(txid);

    return true;
}

bool WalletManager::isTransactionAbandoned(const std::string& txid) const {
    return abandoned_transactions_.find(txid) != abandoned_transactions_.end();
}

WalletManager::AbandonmentInfo WalletManager::getAbandonmentInfo(const std::string& txid) const {
    auto lease=const_cast<WalletManager&>(*this).AcquireDatabaseLease();
    AbandonmentInfo info;
    info.success = false;
    info.inputs_returned = 0;
    info.amount_returned = 0.0;

    if (!db_) {
        info.error = "Wallet not loaded";
        return info;
    }

    for(const auto& p:getPendingPayments())if(p.txid==txid) {
        info.error="Payment retains durable input reservations; reconciliation is required";
        return info;
    }

    // Check if transaction exists
    sqlite3_stmt* stmt;
    const char* check_sql = "SELECT confirmations FROM transactions WHERE txid = ?";

    if (!SqlLog::prepare(&stmt, db_, check_sql, "check-tx-exists")) {
        info.error = "Database error";
        return info;
    }

    sqlite3_bind_text(stmt, 1, txid.c_str(), -1, SQLITE_STATIC);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        info.error = "Transaction not found in wallet";
        return info;
    }

    int confirmations = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    if (confirmations > 0) {
        info.error = "Cannot abandon confirmed transaction";
        return info;
    }

    // Note: The wallet DB doesn't track which transaction spent which UTXO,
    // so we can't calculate exact inputs_returned. The abandonment still works
    // (inputs become spendable again when the transaction is no longer considered),
    // we just don't report detailed statistics.
    info.inputs_returned = 0;
    info.amount_returned = 0.0;
    info.success = true;
    info.error = "";

    return info;
}

// Get all addresses belonging to the current wallet
std::vector<std::string> WalletManager::getWalletAddresses() const {
    std::vector<std::string> addresses;

    if (!db_) {
        return addresses;
    }

    sqlite3_stmt* stmt;
    // Per-wallet database schema - no wallet_id column needed
    const char* sql = "SELECT address FROM addresses";

    if (!SqlLog::prepare(&stmt, db_, sql, "get-wallet-addresses")) {
        return addresses;
    }

    // No binding needed - query all addresses in this wallet's database

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* address = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (address) {
            addresses.push_back(address);
        }
    }

    sqlite3_finalize(stmt);
    return addresses;
}

// Add a transaction to the wallet database
// Phase 36: Added height parameter for reorg handling
bool WalletManager::addTransaction(const std::string& txid, const std::string& address, double amount,
                                 const std::string& category, bool is_coinbase,
                                 const std::string& label, int64_t time, uint32_t height) {
    if (!db_ || current_wallet_id_ == -1) {
        return false;
    }

    if (time == 0) {
        time = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    // Confirmations:
    // - height == 0 => unconfirmed (mempool), keep at 0
    // - height > 0  => derive from current tip when available
    int confirmations = 0;
    if (height > 0) {
        confirmations = (current_blockchain_height_ >= height)
            ? static_cast<int>(current_blockchain_height_ - height + 1)
            : 1;
    }

    sqlite3_stmt* stmt = nullptr;
    const char* sql = R"(
        INSERT OR REPLACE INTO transactions
        (wallet_id, txid, address, amount, confirmations, category, label, time, is_coinbase, height)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )";

    const bool prepared = SqlLog::prepare(&stmt, db_, sql, "add-transaction");
    if (!prepared) {
        return false;
    }

    int bind_index = 1;
    sqlite3_bind_int(stmt, bind_index++, current_wallet_id_);
    sqlite3_bind_text(stmt, bind_index++, txid.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, bind_index++, address.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_double(stmt, bind_index++, amount);
    sqlite3_bind_int(stmt, bind_index++, confirmations);
    sqlite3_bind_text(stmt, bind_index++, category.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, bind_index++, label.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, bind_index++, time);
    sqlite3_bind_int(stmt, bind_index++, is_coinbase ? 1 : 0);
    sqlite3_bind_int(stmt, bind_index++, static_cast<int>(height));
    
    int result = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    
    if (result == SQLITE_DONE) {
        WLOG_INFO("Added transaction to wallet: " + txid + " (" + category + ") " +
                             std::to_string(amount) + " DIN to " + address);
        return true;
    } else {
        WLOG_ERR("Failed to add transaction to wallet: " + std::string(sqlite3_errmsg(db_)));
        return false;
    }
}

bool WalletManager::confirmTransaction(const std::string& txid, uint32_t height, std::string* error) {
    if (error) error->clear();
    if (!db_ || current_wallet_id_ == -1 || txid.empty() || height == 0) {
        if (error) *error = "Wallet confirmation requires a selected wallet and valid identity";
        return false;
    }

    if (!columnExists(db_, "transactions", "height") ||
        !columnExists(db_, "transactions", "confirmations")) {
        if (error) *error = "transactions table lacks height/confirmations columns";
        WLOG_WARN("confirmTransaction: transactions table lacks height/confirmations columns");
        return false;
    }

    const uint32_t tip_height = std::max(current_blockchain_height_, height);
    const int confirmations = static_cast<int>(tip_height - height + 1);
    const bool has_wallet_id = columnExists(db_, "transactions", "wallet_id");

    sqlite3_stmt* stmt = nullptr;
    const char* sql_with_wallet_id = R"(
        UPDATE transactions
        SET height = ?, confirmations = ?
        WHERE wallet_id = ? AND txid = ?
    )";
    const char* sql_without_wallet_id = R"(
        UPDATE transactions
        SET height = ?, confirmations = ?
        WHERE txid = ?
    )";

    const bool prepared = has_wallet_id
        ? SqlLog::prepare(&stmt, db_, sql_with_wallet_id, "confirm-transaction(with-wallet-id)")
        : SqlLog::prepare(&stmt, db_, sql_without_wallet_id, "confirm-transaction(no-wallet-id)");
    if (!prepared) {
        if (error) *error = sqlite3_errmsg(db_);
        return false;
    }

    int bind_index = 1;
    int bound = sqlite3_bind_int(stmt, bind_index++, static_cast<int>(height));
    if (bound == SQLITE_OK) bound = sqlite3_bind_int(stmt, bind_index++, confirmations);
    if (bound == SQLITE_OK && has_wallet_id)
        bound = sqlite3_bind_int(stmt, bind_index++, current_wallet_id_);
    if (bound == SQLITE_OK)
        bound = sqlite3_bind_text(stmt, bind_index++, txid.c_str(), -1, SQLITE_STATIC);
    if (bound != SQLITE_OK) {
        if (error) *error = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        return false;
    }

    const int result = sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);

    if (result != SQLITE_DONE) {
        if (error) *error = sqlite3_errmsg(db_);
        WLOG_ERR("Failed to confirm transaction " + txid + ": " +
                 std::string(sqlite3_errmsg(db_)));
        return false;
    }

    if (changes > 0) {
        WLOG_INFO("Confirmed wallet transaction " + txid +
                  " at height " + std::to_string(height) +
                  " (" + std::to_string(confirmations) + " confirmations)");
        return true;
    }

    return false;
}

namespace {
// Caller owns the surrounding checked transaction. Chain rollback changes
// confirmation metadata; an existing outgoing intent remains local history.
void UnconfirmOutgoingHistoryAtHeight(sqlite3* db, int wallet_id, uint32_t height, bool scoped) {
    if (sqlite3_get_autocommit(db)) throw std::logic_error("History rewind requires its transaction owner");
    IssuedStatement statement(db, scoped
        ? "UPDATE transactions SET height=0,confirmations=0 WHERE wallet_id=? AND height=? AND category IN ('send','shield') AND amount<0"
        : "UPDATE transactions SET height=0,confirmations=0 WHERE height=? AND category IN ('send','shield') AND amount<0");
    int parameter=1;
    if(scoped) statement.Int(parameter++,wallet_id);
    statement.Int(parameter,height);statement.Done();
}
}

bool WalletManager::removeTransactionsAtHeight(uint32_t height) {
    const auto lease=AcquireDatabaseLease();
    if(!db_ || current_wallet_id_==-1) return false;
    if(height==0 || height>static_cast<uint32_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("Wallet history rewind height is out of range");
    IssuedAddressTransaction transaction(db_);
    const bool scoped=IssuanceWalletColumn(db_,"transactions");
    UnconfirmOutgoingHistoryAtHeight(db_,current_wallet_id_,height,scoped);
    IssuedStatement statement(db_,scoped
        ? "DELETE FROM transactions WHERE wallet_id=? AND height=?"
        : "DELETE FROM transactions WHERE height=?");
    int parameter=1;if(scoped)statement.Int(parameter++,current_wallet_id_);
    statement.Int(parameter,height);statement.Done();transaction.Commit();
    return true;
}

// Analyze a raw transaction to determine its impact on wallet addresses
bool WalletManager::analyzeTransaction(const char* raw_hex, const std::vector<std::string>& wallet_addresses, 
                                     TransactionInfo& tx, uint32_t height) const {
    if (!raw_hex) return false;
    
    // For now, implement a simplified transaction analysis
    // In production, this would parse the raw transaction hex
    
    // Check if this is a coinbase transaction (simplified detection)
    std::string hex_str(raw_hex);
    bool is_coinbase = (height == 0) || (hex_str.find("0000000000000000000000000000000000000000000000000000000000000000") != std::string::npos);
    
    tx.is_coinbase = is_coinbase;
    
    if (is_coinbase) {
        // Mining reward transaction
        tx.category = "generate";
        tx.amount = calculateMiningReward(height);
        
        // For mining rewards, use the first wallet address as the recipient
        if (!wallet_addresses.empty()) {
            tx.address = wallet_addresses[0];
            tx.label = "Mining reward";
            return true;
        }
    } else {
        // Regular transaction - would need full parsing to determine inputs/outputs
        // For now, assume it's a receive transaction
        tx.category = "receive";
        tx.amount = 1.0; // Placeholder - would parse actual amount from outputs
        
        if (!wallet_addresses.empty()) {
            tx.address = wallet_addresses[0];
            tx.label = "Received";
            return true;
        }
    }
    
    return false;
}

// Calculate mining reward based on height (simplified)
double WalletManager::calculateMiningReward(uint32_t height) const {
    if (height == 0) {
        return 100000.0; // Genesis block reward
    } else if (height == 1) {
        return 2000000.0; // Developer fund
    } else {
        // CPU-friendly phase: 99 DIN per block
        // This is simplified - in production would use the actual DineroAlgorithm
        return 99.0;
    }
}

// Address generation methods
std::string WalletManager::getNewAddress(const std::string& label, const std::string& address_type) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if(!db_ || !sqlite3_get_autocommit(db_))return "";
    if (!hasActiveWallet()) {
        WLOG_ERR("No active wallet for address generation");
        return "";
    }

    if (current_wallet_id_ == -1) {
        WLOG_ERR("No wallet ID set for address generation");
        return "";
    }
    {
        auto lease=AcquireDatabaseLease();
        if (lease->TypedTransparentState()!=LegacyTransparentState::Absent) {
            WLOG_WARN("Transparent-only wallet cannot issue a new receive address before Orchard enrollment");
            return "";
        }
    }

    // ═══════════════════════════════════════════════════════════════
    // Phase 3C: Descriptor-Based Address Generation
    // ═══════════════════════════════════════════════════════════════
    // Check if there's an active descriptor for receive addresses.
    // Wallet is taproot-only; descriptor policy can only confirm taproot.
    std::string effective_address_type = "taproot";

    // Legacy/segwit requests are explicitly ignored in taproot-only mode.
    if (!address_type.empty()) {
        std::string requested;
        requested.reserve(address_type.size());
        for (char c : address_type) {
            requested.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (requested != "taproot" && requested != "p2tr" && requested != "bech32m" &&
            requested != "witness_v1_taproot") {
            WLOG_WARN("Taproot-only mode: ignoring non-taproot address_type request '" + address_type + "'");
        }
    }

    if (descriptor_store_) {
        // Get all active descriptors
        std::vector<din::DescriptorRecord> active_descriptors = descriptor_store_->listDescriptors(true);  // active_only=true

        // Find the receive (is_change=false) descriptor
        for (const auto& desc : active_descriptors) {
            if (!desc.is_change) {
                if (desc.policy == "BIP86") {
                    effective_address_type = "taproot";
                    WLOG_INFO("[Descriptor] Using active BIP86 receive descriptor (id=" + std::to_string(desc.id) +
                             ", account=" + std::to_string(desc.account) + ") → Taproot address generation");
                } else if (desc.policy == "BIP84") {
                    WLOG_WARN("[Descriptor] Active BIP84 receive descriptor (id=" + std::to_string(desc.id) +
                             ", account=" + std::to_string(desc.account) + ") ignored in taproot-only mode");
                } else {
                    WLOG_WARN("[Descriptor] Unknown policy '" + desc.policy + "' (id=" + std::to_string(desc.id) +
                             ") → keeping Taproot-only generation");
                }
                break;  // Use first active receive descriptor
            }
        }

        // Log if no active descriptor was found
        if (effective_address_type == "taproot" && !active_descriptors.empty()) {
            WLOG_INFO("[Descriptor] No active BIP86 receive descriptor found → keeping Taproot-only generation");
        }
    } else {
        // No descriptor store configured
        WLOG_DEBUG("[Descriptor] DescriptorStore not configured → using Taproot-only generation");
    }

    // ═══════════════════════════════════════════════════════════════
    // Phase 6D: Generate address using BIP84 (legacy) or BIP86 (taproot)
    // ═══════════════════════════════════════════════════════════════

    // Check if master seed is available. For unencrypted wallets, recover defensively.
    if (master_seed_.empty() && !wallet_locked_) {
        auto seed_opt = loadMasterSeed("");
        if (seed_opt.has_value()) {
            master_seed_ = std::move(seed_opt.value());
            WLOG_INFO("Recovered master seed in-memory for address generation");
        }
    }
    if (master_seed_.empty()) {
        WLOG_ERR("HD wallet not initialized - master seed not available");
        return "";
    }

    // Validate address_type
    if (effective_address_type != "taproot") {
        WLOG_ERR("Invalid address_type: " + effective_address_type);
        return "";
    }

    try {
        IssuedAddressTransaction issuance(db_);
        std::string address;
        std::string script_pubkey;
        std::vector<uint8_t> script_bytes;
        int next_index = getNextAddressIndex(0, 0);

        // ═══ Week 1 Day 2: KeyID storage (descriptor wallet foundation) ═══
        // Declare KeyID variables here so they're accessible at database INSERT
        std::optional<wallet::KeyID> key_id;           // Primary KeyID
        std::optional<wallet::KeyID> internal_key_id;  // Taproot: internal key
        std::optional<wallet::KeyID> output_key_id;    // Taproot: tweaked output key

        if (effective_address_type == "taproot") {
            // ═══ BIP86 Taproot Address Generation: m/86'/1448'/0'/0/index ═══
            // The shared derivation keeps native v3 pool rows byte-identical.
            auto row = DeriveBip86Row(master_seed_, 0, next_index, logger_);
            address = std::move(row.address);
            script_bytes = std::move(row.script);
            script_pubkey = std::move(row.script_hex);
            internal_key_id = row.internal;
            output_key_id = row.output;
            key_id = row.key;
            WLOG_INFO("[Taproot] Successfully generated Taproot address: " + address);
        } else {
            // ═══ BIP84 Legacy (P2WPKH) Address Generation ═══
            auto master_key = dinero::crypto::HDKeychain::fromSeed(master_seed_);
            auto derived_key = dinero::crypto::HDKeychain::deriveBIP84(
                master_key,
                dinero::consensus::DINERO_COIN_TYPE,
                0,  // account 0
                0,  // external chain (receive addresses)
                static_cast<uint32_t>(next_index)
            );

            // Get address and public key
            address = derived_key.getAddress(dinero::HrpForActiveNetworkRef());
            auto hash160 = derived_key.getHash160();

            // Create scriptPubKey (P2WPKH: 0014 + 20-byte hash)
            script_pubkey = "0014" + bytesToHex(hash160.data(), hash160.size());

            // ═══ Week 1 Day 2: Compute KeyID for BIP84 ═══
            // For P2WPKH, we only need one KeyID (from compressed pubkey)
            // internal_key_id and output_key_id remain NULL for non-Taproot
            auto pubkey_33 = derived_key.getPublicKey();
            if (pubkey_33.size() != 33) {
                WLOG_ERR("[BIP84] Derived pubkey is not 33 bytes");
                return "";
            }

            // Convert std::array to std::vector for ComputeKeyID
            std::vector<uint8_t> pubkey_vec(pubkey_33.begin(), pubkey_33.end());
            key_id = wallet::ComputeKeyID(pubkey_vec);
            WLOG_INFO("[BIP84] Computed KeyID: " + wallet::KeyIDToHex(key_id.value()));

            // Convert to bytes for watch_scripts table
            for (size_t i = 0; i < script_pubkey.length(); i += 2) {
                std::string byte_str = script_pubkey.substr(i, 2);
                uint8_t byte = static_cast<uint8_t>(std::stoul(byte_str, nullptr, 16));
                script_bytes.push_back(byte);
            }
        }

        const uint32_t purpose=(effective_address_type=="taproot")?86:84;
        const std::string derivation_path="m/"+std::to_string(purpose)+"'/"+
            std::to_string(dinero::consensus::DINERO_COIN_TYPE)+"'/0'/0/"+std::to_string(next_index);
        PersistIssuedAddress(db_,0,next_index,address,label,
            effective_address_type=="taproot"?"p2tr":"p2wpkh",script_pubkey,script_bytes,derivation_path,
            key_id,internal_key_id,output_key_id);
        issuance.Commit();
        // Live recognition follows the durable tuple. If publication throws,
        // the issued address remains retained for ordinary reopen/recovery.

        // Register with UTXOIndex if available (daemon mode).
        // In standalone/test contexts, WalletManager can operate without UTXOIndex.
        if (utxo_index_) {
            utxo_index_->RegisterAddress(script_bytes, derivation_path);
            WLOG_INFO("[wallet.getnewaddress] ✅ Registered address " + address + " with UTXOIndex");
        } else {
            WLOG_WARN("[wallet.getnewaddress] UTXOIndex not initialized; skipping address registration (standalone mode)");
        }

        WLOG_INFO("✅ Generated HD address: " + address + " at path: " + derivation_path);
        return address;

    } catch (const std::exception& e) {
        WLOG_ERR("Failed to generate HD address: " + std::string(e.what()));
        return "";
    }
}

std::string WalletManager::getNewChangeAddress(const std::string& label, const std::string& address_type) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if(!db_ || !sqlite3_get_autocommit(db_))return "";
    if (!hasActiveWallet()) {
        WLOG_ERR("No active wallet for change address generation");
        return "";
    }

    if (current_wallet_id_ == -1) {
        WLOG_ERR("No wallet ID set for change address generation");
        return "";
    }
    {
        auto lease=AcquireDatabaseLease();
        if (lease->TypedTransparentState()!=LegacyTransparentState::Absent) {
            WLOG_WARN("Transparent-only wallet cannot issue a new change address before Orchard enrollment");
            return "";
        }
    }

    std::string effective_address_type = "taproot";
    if (!address_type.empty()) {
        std::string requested;
        requested.reserve(address_type.size());
        for (char c : address_type) {
            requested.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (requested != "taproot" && requested != "p2tr" && requested != "bech32m" &&
            requested != "witness_v1_taproot") {
            WLOG_WARN("Taproot-only mode: ignoring non-taproot change address_type request '" + address_type + "'");
        }
    }

    // ═══════════════════════════════════════════════════════════════
    // Generate change address using BIP84 (legacy) or BIP86 (taproot)
    // ═══════════════════════════════════════════════════════════════

    // Check if master seed is available
    if (master_seed_.empty()) {
        WLOG_ERR("HD wallet not initialized - master seed not available");
        return "";
    }

    try {
        IssuedAddressTransaction issuance(db_);
        // Get next change address index
        int next_index = getNextAddressIndex(0, 1);

        // Create master key from seed
        auto master_key = dinero::crypto::HDKeychain::fromSeed(master_seed_);

        std::string address;
        std::string script_pubkey;
        std::vector<uint8_t> script_bytes;

        // Week 1 Day 2: Compute KeyIDs for descriptor wallet
        std::optional<wallet::KeyID> key_id;
        std::optional<wallet::KeyID> internal_key_id;
        std::optional<wallet::KeyID> output_key_id;

        if (effective_address_type == "taproot") {
            // BIP86 change: m/86'/1448'/0'/1/index
            auto account_key = master_key.derive(86 | 0x80000000);
            auto coin_key = account_key.derive(dinero::consensus::DINERO_COIN_TYPE | 0x80000000);
            auto account0_key = coin_key.derive(0 | 0x80000000);
            auto change_key = account0_key.derive(1);  // change chain
            auto derived_key = change_key.derive(static_cast<uint32_t>(next_index));

            auto pubkey = derived_key.getPublicKey();
            if (pubkey.size() != 33) {
                WLOG_ERR("[Taproot] Derived change pubkey is not 33 bytes");
                return "";
            }

            std::vector<uint8_t> xonly_pubkey(pubkey.begin() + 1, pubkey.end());
            std::array<uint8_t, 32> output_key{};
            if (!ComputeTaprootOutputKey(xonly_pubkey, output_key, logger_)) {
                return "";
            }

            // Week 1 Day 2: Compute KeyIDs for Taproot change address
            std::array<uint8_t, 32> xonly_internal;
            std::copy(xonly_pubkey.begin(), xonly_pubkey.end(), xonly_internal.begin());
            internal_key_id = wallet::ComputeKeyIDFromXOnly(xonly_internal);
            output_key_id = wallet::ComputeKeyIDFromXOnly(output_key);
            key_id = internal_key_id.value();

            std::string hrp = dinero::HrpForActiveNetworkRef();
            if (hrp.empty()) {
                hrp = "din";
            }

            std::vector<uint8_t> witness_program(output_key.begin(), output_key.end());
            address = bech32::Encode(hrp, 1, witness_program, bech32::Encoding::BECH32M);
            if (address.empty()) {
                WLOG_ERR("[Taproot] Failed to encode Taproot change address");
                return "";
            }

            script_bytes.push_back(0x51);
            script_bytes.push_back(0x20);
            script_bytes.insert(script_bytes.end(), output_key.begin(), output_key.end());
            script_pubkey = "5120" + bytesToHex(output_key.data(), output_key.size());
        } else {
            // BIP84 change: m/84'/1448'/0'/1/index
            auto derived_key = dinero::crypto::HDKeychain::deriveBIP84(
                master_key,
                dinero::consensus::DINERO_COIN_TYPE,
                0,  // account 0
                1,  // internal chain (change addresses)
                static_cast<uint32_t>(next_index)
            );

            // Get address and public key
            address = derived_key.getAddress(dinero::HrpForActiveNetworkRef());
            auto hash160 = derived_key.getHash160();

            // Create scriptPubKey (P2WPKH: 0014 + 20-byte hash)
            script_pubkey = "0014" + bytesToHex(hash160.data(), hash160.size());

            // Week 1 Day 2: Compute KeyID for P2WPKH change address
            auto pubkey_33 = derived_key.getPublicKey();
            if (pubkey_33.size() == 33) {
                std::vector<uint8_t> pubkey_vec(pubkey_33.begin(), pubkey_33.end());
                key_id = wallet::ComputeKeyID(pubkey_vec);
            }

            // Convert to bytes for watch_scripts table
            for (size_t i = 0; i < script_pubkey.length(); i += 2) {
                std::string byte_str = script_pubkey.substr(i, 2);
                uint8_t byte = static_cast<uint8_t>(std::stoul(byte_str, nullptr, 16));
                script_bytes.push_back(byte);
            }
        }

        const uint32_t purpose=(effective_address_type=="taproot")?86:84;
        const std::string derivation_path="m/"+std::to_string(purpose)+"'/"+
            std::to_string(dinero::consensus::DINERO_COIN_TYPE)+"'/0'/1/"+std::to_string(next_index);
        PersistIssuedAddress(db_,1,next_index,address,label,
            effective_address_type=="taproot"?"p2tr":"p2wpkh",script_pubkey,script_bytes,derivation_path,
            key_id,internal_key_id,output_key_id);
        issuance.Commit();
        // Live recognition follows the durable tuple. If publication throws,
        // the issued address remains retained for ordinary reopen/recovery.

        // Register with UTXOIndex if available (daemon mode).
        if (utxo_index_) {
            utxo_index_->RegisterAddress(script_bytes, derivation_path);
            WLOG_INFO("[wallet.getnewchangeaddress] ✅ Registered change address " + address + " with UTXOIndex");
        } else {
            WLOG_WARN("[wallet.getnewchangeaddress] UTXOIndex not initialized; skipping change address registration (standalone mode)");
        }

        WLOG_INFO("✅ Generated HD change address: " + address + " at path: " + derivation_path);
        return address;

    } catch (const std::exception& e) {
        WLOG_ERR("Failed to generate HD change address: " + std::string(e.what()));
        return "";
    }
}

// UTXO Management for spending (using WalletManager::WalletUTXO from header)

std::vector<WalletManager::WalletUTXO> WalletManager::getAvailableUTXOs() const {
    std::vector<WalletManager::WalletUTXO> utxos;
    
    if (current_wallet_id_ == -1) {
        return utxos;
    }
    
    // Get current blockchain height for maturity calculation
    uint32_t current_height = current_blockchain_height_;
    
    // Attach blockchain database and query UTXOs via join with watch_scripts
    const char* attach_sql = "ATTACH DATABASE './blockchain.db' AS chain";
    if (sqlite3_exec(db_, attach_sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
        WLOG_ERR("getAvailableUTXOs: Failed to attach blockchain database: " + std::string(sqlite3_errmsg(db_)));
        return utxos;
    }
    
    sqlite3_stmt* stmt;
    const char* sql = R"(
        SELECT 
            lower(hex(u.tx_hash)) AS txid,
            u.output_index AS vout,
            u.amount,
            u.block_height AS height,
            u.is_coinbase,
            w.path,
            w.is_change,
            lower(hex(u.script_pubkey)) AS script_pubkey_hex
        FROM chain.utxo u
        JOIN watch_scripts w ON u.script_pubkey = w.script_pubkey
        WHERE (u.is_coinbase = 0) OR (u.block_height <= ?1 - 100)
        ORDER BY u.amount ASC
    )";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getAvailableUTXOs: prepare failed: " + std::string(sqlite3_errmsg(db_)));
        sqlite3_exec(db_, "DETACH DATABASE chain", nullptr, nullptr, nullptr);
        return utxos;
    }

    // Bind current height for coinbase maturity calculation
    rc = sqlite3_bind_int(stmt, 1, current_height);
    if (rc != SQLITE_OK) {
        WLOG_ERR("getAvailableUTXOs: bind failed: " + std::string(sqlite3_errmsg(db_)));
        sqlite3_finalize(stmt);
        sqlite3_exec(db_, "DETACH DATABASE chain", nullptr, nullptr, nullptr);
        return utxos;
    }
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        // SEATBELT: Validate txid before use
        const char* txid_cstr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (!txid_cstr || strlen(txid_cstr) == 0) {
            logCorruptRow("chain.utxo", "tx_hash", "NULL or empty txid");
            continue;  // Skip this row, continue with others
        }

        WalletManager::WalletUTXO utxo;
        utxo.txid = txid_cstr;
        utxo.vout = sqlite3_column_int(stmt, 1);
        utxo.amount_una = sqlite3_column_int64(stmt, 2);
        utxo.amount_din = static_cast<double>(utxo.amount_una) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        utxo.height = sqlite3_column_int(stmt, 3);
        utxo.is_coinbase = sqlite3_column_int(stmt, 4) != 0;
        utxo.confirmations = current_height - utxo.height + 1;

        // Get address from path (simplified - in real implementation derive from path)
        const char* path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        utxo.address = path ? std::string(path) : "unknown";
        utxo.derivation_path = path ? std::string(path) : "";

        const char* script_pubkey_hex = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 7));
        utxo.script_pubkey = script_pubkey_hex ? std::string(script_pubkey_hex) : "";
        
        // Calculate maturity and spendability
        utxo.is_mature = !utxo.is_coinbase || (utxo.confirmations >= 100);
        utxo.spendable = utxo.confirmations >= 1 && utxo.is_mature;
        utxo.label = "";
        utxo.is_spent = false;

        if (utxo.spendable) {
            utxos.push_back(utxo);
        }
    }
    
    sqlite3_finalize(stmt);
    sqlite3_exec(db_, "DETACH DATABASE chain", nullptr, nullptr, nullptr);
    
    WLOG_INFO("getAvailableUTXOs: Found " + std::to_string(utxos.size()) + " spendable UTXOs from chainstate");
    return utxos;
}

// ============================================================================
// Phase W.2.6: Wallet Scan Status API
// ============================================================================

/**
 * @brief Get current wallet scan status
 *
 * Returns snapshot of wallet scan progress for sync UX.
 * Thread-safe, read-only.
 */
WalletManager::WalletScanStatus WalletManager::GetScanStatus(uint32_t chain_height) const {
    WalletScanStatus status;

    // Use provided chain_height or fall back to cached value
    status.chain_height = (chain_height > 0) ? chain_height : current_blockchain_height_;

    if (!db_) {
        status.scan_height = 0;
        status.is_scanning = false;
        return status;
    }

    // Query sync_meta table for actual rescan progress
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT last_scanned_height, scan_complete FROM sync_meta WHERE id = 1";

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            status.scan_height = static_cast<uint32_t>(sqlite3_column_int(stmt, 0));
            // Historical rescan completion and current runtime delivery are
            // separate. A completed scan can still lag newly selected blocks.
            status.is_scanning = status.scan_height < status.chain_height;
        } else {
            // No sync_meta entry - never scanned
            status.scan_height = 0;
            status.is_scanning = false;
        }
        sqlite3_finalize(stmt);
    } else {
        status.scan_height = 0;
        status.is_scanning = false;
    }

    return status;
}

// ============================================================================
// Wallet rescan functionality
// ============================================================================
// Architecture: Wallet is a READ-ONLY consumer of validated blocks.
// Direction: Consensus UTXO (authoritative) -> Wallet index (derived, rebuildable)
// This function scans the canonical chain and populates wallet-local state.
// ============================================================================

bool WalletManager::rescanBlockchain(int start_height,
                                     int gap_limit,
                                     const wallet::IWalletChainView* view) {
    return RescanBlockchainImpl(start_height, gap_limit, view, nullptr, 0);
}

bool WalletManager::snapshotRecoveryAlreadyApplied(uint32_t height,const std::string& hash) {
    auto lease=AcquireDatabaseLease();if(!lease->Database())return false;
    IssuedStatement exists(db_,"SELECT 1 FROM sqlite_schema WHERE type='table' AND name='wallet_snapshot_recovered_blocks'");
    const auto present=sqlite3_step(exists.value.get());if(present==SQLITE_DONE)return false;
    if(present!=SQLITE_ROW)throw std::runtime_error("Recovery block cache unavailable");
    exists.Done();IssuedStatement bounds(db_,"SELECT MIN(height),MAX(height) FROM wallet_snapshot_recovered_blocks");
    if(sqlite3_step(bounds.value.get())!=SQLITE_ROW)throw std::runtime_error("Recovery block bounds unavailable");
    if(sqlite3_column_type(bounds.value.get(),0)==SQLITE_NULL)return false;
    const auto base=sqlite3_column_int64(bounds.value.get(),0),tip=sqlite3_column_int64(bounds.value.get(),1);
    if(height<uint64_t(base))return true;
    if(height>uint64_t(tip))return false;
    IssuedStatement block(db_,"SELECT hash FROM wallet_snapshot_recovered_blocks WHERE height=?");block.Int(1,height);
    if(sqlite3_step(block.value.get())!=SQLITE_ROW)throw std::runtime_error("Recovery block cache has a gap");
    const auto* value=reinterpret_cast<const char*>(sqlite3_column_text(block.value.get(),0));
    if(!value||hash!=value)throw std::runtime_error("Queued wallet block differs from recovered selected source");
    return true;
}

bool WalletManager::RescanFromSelectedHistory(int start_height, int gap_limit,
                                              const SelectedWalletHistory& prepared,
                                              uint64_t expected_session) {
    return RescanBlockchainImpl(start_height, gap_limit, nullptr, &prepared, expected_session);
}

bool WalletManager::SoleDatabaseLeaseHeld() const {
    std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_);
    return database_leases_ == 1;
}

bool WalletManager::InitialPqMasterPresentInTransaction(const std::vector<uint8_t>& seed) {
    return loadInitialPqMaster(seed).has_value();
}

bool WalletManager::RescanBlockchainImpl(int start_height, int gap_limit,
                                        const wallet::IWalletChainView* view,
                                        const SelectedWalletHistory* prepared, uint64_t expected_session) {
    if (!view && !prepared) return false;
    std::unique_ptr<DatabaseLease> database_lease;
    try { database_lease = AcquireDatabaseLease(); }
    catch (...) { return false; }
    // Authenticated recovery may apply an owned SelectedWalletHistory. The
    // mutable chain-view scanner cannot grant a v3 recovery receipt and may
    // derive addresses or replace ordinary coin/sync rows.
    if (full_archive_v3_legacy_rescans_disabled_ && !prepared) return false;
    if (!db_ || current_wallet_id_ == -1 || !sqlite3_get_autocommit(db_)) return false;
    if (prepared && (database_leases_ != 1 || !expected_session ||
        database_lease->Session() != expected_session || (prepared->blocks_.empty() && !prepared->snapshot_) ||
        prepared->network_ != Params().network_id ||
        prepared->genesis_ != uint256::FromHexUnsafe(Params().genesis_hash))) return false;

    // The prepared path reads only owned immutable bodies. The legacy path
    // still reads mutable archival data. Neither grants a recovery receipt.
    auto checked = [&](int result, int expected) {
        if (result != expected)
            throw std::runtime_error(std::string("Block rescan SQL failed: ") + sqlite3_errmsg(db_));
    };
    using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
    auto prepare = [&](const char* sql) {
        sqlite3_stmt* raw = nullptr;
        const int rc = sqlite3_prepare_v2(db_, sql, -1, &raw, nullptr);
        Statement statement(raw, sqlite3_finalize);
        checked(rc, SQLITE_OK);
        return statement;
    };
    auto watch_scripts = [&] {
        std::set<std::vector<uint8_t>> scripts;
        auto statement = prepare("SELECT script_pubkey FROM watch_scripts");
        int rc;
        while ((rc = sqlite3_step(statement.get())) == SQLITE_ROW) {
            const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(statement.get(), 0));
            const int size = sqlite3_column_bytes(statement.get(), 0);
            if (sqlite3_column_type(statement.get(), 0) != SQLITE_BLOB || !bytes || size <= 0)
                throw std::runtime_error("Block rescan watch script unavailable");
            scripts.emplace(bytes, bytes + size);
        }
        checked(rc, SQLITE_DONE);
        return scripts;
    };
    bool owned_transaction = false;
    std::unique_lock<std::mutex> height_lock(height_mu_, std::defer_lock);
    uint32_t tip_height = 0;
    try {
        if (prepared) {
            const auto end=uint64_t(prepared->first_height_)+
                (prepared->blocks_.empty()?prepared->typed_tail_.size():prepared->blocks_.size());
            if (!end || end>uint64_t(INT32_MAX)+1 ||
                (!prepared->blocks_.empty()&&prepared->blocks_.back().GetHash()!=prepared->tip_))return false;
            tip_height=uint32_t(end-1);
            if(prepared->snapshot_&&(prepared->snapshot_->height+1!=prepared->first_height_ ||
                (!utxo_index_) || wallet_locked_))return false;
        } else {
            const auto tip = view->GetTip();
            if (!tip || tip->height < 0) return false;
            tip_height = static_cast<uint32_t>(tip->height);
        }
        start_height = std::max(start_height, 0);
        // An unavailable requested prefix is not a completed empty scan. In
        // particular a phone may select a snapshot tip while the archival tip
        // is still genesis; callers must not earn a recovery marker from this.
        if (static_cast<uint32_t>(start_height) > tip_height && !(prepared&&prepared->snapshot_&&uint32_t(start_height)==tip_height+1)) return false;
        if (gap_limit < 0) return false;
        auto scripts = watch_scripts();
        if(prepared&&prepared->snapshot_&&scripts!=prepared->snapshot_scripts_)return false;
        // Preserve existing address discovery. Issued addresses are durable
        // independently of the scan and must not be rolled back with effects.
        if (scripts.size() < uint64_t(gap_limit) * 2 && !master_seed_.empty()) {
            for (int i = getNextAddressIndex(0, 0); i < gap_limit; ++i)
                if (getNewAddress("", "taproot").empty()) throw std::runtime_error("Block rescan address unavailable");
            for (int i = getNextAddressIndex(0, 1); i < gap_limit; ++i)
                if (getNewChangeAddress("", "taproot").empty()) throw std::runtime_error("Block rescan address unavailable");
            scripts = watch_scripts();
        }
        if (scripts.empty()) return true;
        exec(db_, "PRAGMA synchronous=FULL");
        {
            auto policy = prepare("PRAGMA synchronous");
            checked(sqlite3_step(policy.get()), SQLITE_ROW);
            if (sqlite3_column_int(policy.get(), 0) != 2)
                throw std::runtime_error("Block rescan durability unavailable");
            checked(sqlite3_step(policy.get()), SQLITE_DONE);
        }
        exec(db_, "BEGIN IMMEDIATE");
        owned_transaction = true;
        // Cleanup and every required SQL effect/progress update share this
        // transaction. Never adopt, commit or roll back a caller's transaction.
        {
            auto remove = prepare("DELETE FROM utxos WHERE wallet_id=? AND height>=?");
            checked(sqlite3_bind_int(remove.get(), 1, current_wallet_id_), SQLITE_OK);
            checked(sqlite3_bind_int(remove.get(), 2, start_height), SQLITE_OK);
            checked(sqlite3_step(remove.get()), SQLITE_DONE);
            auto restore = prepare("UPDATE utxos SET is_spent=0,spent_txid=NULL,spent_height=NULL WHERE wallet_id=? AND spent_height>=?");
            checked(sqlite3_bind_int(restore.get(), 1, current_wallet_id_), SQLITE_OK);
            checked(sqlite3_bind_int(restore.get(), 2, start_height), SQLITE_OK);
            checked(sqlite3_step(restore.get()), SQLITE_DONE);
        }
        if(prepared&&prepared->snapshot_){
            if(HasUnminedOutgoing(db_,current_wallet_id_))throw std::runtime_error("Pending outgoing payment prevents snapshot reconciliation");
            auto clear=prepare("DELETE FROM utxos WHERE wallet_id=? AND is_spent=0");
            checked(sqlite3_bind_int(clear.get(),1,current_wallet_id_),SQLITE_OK);checked(sqlite3_step(clear.get()),SQLITE_DONE);
            for(const auto& coin:prepared->snapshot_->coins){
                if(!scripts.contains(coin.script))continue;
                if(!coin.maturity_bound&&!prepared->verified_legacy_origins_.contains({coin.txid,coin.output}))
                    throw std::runtime_error("Owned legacy creation metadata is not authenticated");
                std::string script;static constexpr char digits[]="0123456789abcdef";
                for(const auto byte:coin.script){script+=digits[byte>>4];script+=digits[byte&15];}
                auto address=extractAddressFromScript(coin.script);if(address.empty())throw std::runtime_error("Owned snapshot script type unsupported");
                auto row=prepare(R"(
                    INSERT INTO utxos(wallet_id,txid,vout,address,amount,script_pubkey,height,is_coinbase,is_spent,created_at)
                    VALUES(?,?,?,?,?,?,?,?,0,?) ON CONFLICT DO UPDATE SET
                    amount=excluded.amount,script_pubkey=excluded.script_pubkey,height=excluded.height,
                    is_coinbase=excluded.is_coinbase,is_spent=0,spent_txid=NULL,spent_height=NULL
                )");
                const auto id=coin.txid.GetHex();
                checked(sqlite3_bind_int(row.get(),1,current_wallet_id_),SQLITE_OK);
                checked(sqlite3_bind_text(row.get(),2,id.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                checked(sqlite3_bind_int64(row.get(),3,coin.output),SQLITE_OK);
                checked(sqlite3_bind_text(row.get(),4,address.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                checked(sqlite3_bind_int64(row.get(),5,coin.amount),SQLITE_OK);
                checked(sqlite3_bind_text(row.get(),6,script.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                checked(sqlite3_bind_int64(row.get(),7,coin.height),SQLITE_OK);
                checked(sqlite3_bind_int(row.get(),8,coin.coinbase),SQLITE_OK);
                checked(sqlite3_bind_int64(row.get(),9,std::time(nullptr)),SQLITE_OK);checked(sqlite3_step(row.get()),SQLITE_DONE);
            }
        }
        // The inclusive loop uses a wider counter so a maximal persisted
        // height cannot wrap to zero and repeatedly replay the source.
        for (uint64_t cursor = static_cast<uint32_t>(start_height); cursor <= tip_height; ++cursor) {
            const auto height = static_cast<uint32_t>(cursor);
            // Three body sources, one writer: typed deltas (v6-recovery stage
            // C), owned prepared bodies, or mutable archival reads.
            const RecoveryTailBlock* delta = prepared && !prepared->typed_tail_.empty()
                ? &prepared->typed_tail_[height-prepared->first_height_] : nullptr;
            RecoveryTailBlock typed_body;
            std::optional<Block> legacy_body;
            const Block* block = nullptr;
            if (!delta) {
                if (!prepared) {
                    const auto hash = view->GetBlockHashAtHeight(static_cast<int32_t>(height));
                    const auto at = " at height " + std::to_string(height);
                    if (!hash) throw std::runtime_error("Block rescan source height unavailable" + at);
                    if (view->IsTypedHeight(static_cast<int32_t>(height))) {
                        if (!view->ReadTypedBlock(*hash, static_cast<int32_t>(height), typed_body))
                            throw std::runtime_error("Block rescan source body unavailable" + at);
                        delta = &typed_body;
                    } else {
                        auto source = view->ReadBlock(*hash);
                        if (!source) throw std::runtime_error("Block rescan source body unavailable" + at);
                        legacy_body = std::move(*source);
                        block = &*legacy_body;
                    }
                } else {
                    block = &prepared->blocks_[height-prepared->first_height_];
                }
            }
            const uint32_t block_time = delta ? delta->timestamp : block->header.timestamp;
            const size_t tx_count = delta ? delta->transactions.size() : block->vtx.size();
            for (size_t tx_index = 0; tx_index < tx_count; ++tx_index) {
                // Normalized transaction views: the SQL effects below stay
                // single-sourced for raw bodies and typed deltas.
                struct OutputView { uint64_t value_una; const std::vector<uint8_t>* script; bool confidential; };
                struct InputView { TxId txid; uint32_t vout; };
                std::string txid; std::vector<OutputView> outs; std::vector<InputView> ins;
                if (delta) {
                    const auto& tx = delta->transactions[tx_index];
                    txid = tx.txid.AsUint256().GetHex();
                    outs.reserve(tx.outputs.size());
                    for (const auto& output : tx.outputs)
                        outs.push_back({output.value_una, &output.script_pub_key, output.is_confidential});
                    ins.reserve(tx.spends.size());
                    for (const auto& spend : tx.spends) ins.push_back({spend.txid, spend.vout});
                } else {
                    const auto& tx = block->vtx[tx_index];
                    txid = tx.GetTxid().AsUint256().GetHex();
                    outs.reserve(tx.vout.size());
                    for (const auto& output : tx.vout)
                        outs.push_back({output.value.GetUna(), &output.scriptPubKey, output.is_confidential});
                    ins.reserve(tx.vin.size());
                    for (const auto& input : tx.vin) ins.push_back({input.prevout.txid, input.prevout.vout});
                }
                const bool coinbase = tx_index == 0;
                std::map<std::string, int64_t> activity;
                std::map<std::string, std::set<std::string>> obsolete_receipt_addresses;
                bool spends_owned = false;
                const auto accumulate = [&](const std::string& address, int64_t value) {
                    auto& amount = activity[address];
                    if ((value > 0 && amount > INT64_MAX - value) ||
                        (value < 0 && amount < INT64_MIN - value))
                        throw std::runtime_error("Block rescan history amount out of range");
                    amount += value;
                };
                for (size_t vout = 0; vout < outs.size(); ++vout) {
                    const auto& output = outs[vout];
                    if (!scripts.count(*output.script)) continue;
                    if (output.confidential)
                        throw std::runtime_error("Block rescan confidential history unsupported");
                    if (output.value_una > uint64_t(INT64_MAX) || vout > UINT32_MAX)
                        throw std::runtime_error("Block rescan owned output out of range");
                    std::string script;
                    static constexpr char hex[] = "0123456789abcdef";
                    script.reserve(output.script->size() * 2);
                    for (const auto byte : *output.script) {
                        script.push_back(hex[byte >> 4]); script.push_back(hex[byte & 15]);
                    }
                    std::string address = extractAddressFromScript(*output.script);
                    if (address.empty()) address = "script:" + script.substr(0, 16);
                    accumulate(address, static_cast<int64_t>(output.value_una));
                    // Earlier recovery used a Bech32 checksum for Taproot and
                    // a display-only script fallback for P2MR. Reconcile only
                    // aliases derived from this authenticated owned output.
                    if (output.script->size()==34 && (*output.script)[1]==0x20) {
                        const auto& spk=*output.script;
                        if(spk[0]==0x51)
                            obsolete_receipt_addresses[address].insert(bech32::Encode("din",1,
                                std::vector<uint8_t>(spk.begin()+2,spk.end()),bech32::Encoding::BECH32));
                        else if(spk[0]==0x53)
                            obsolete_receipt_addresses[address].insert("script:"+script.substr(0,16));
                    }
                    auto row = prepare(R"(
                        INSERT OR IGNORE INTO utxos
                        (wallet_id,txid,vout,address,amount,script_pubkey,height,is_coinbase,is_spent,created_at)
                        VALUES(?,?,?,?,?,?,?,?,0,?)
                    )");
                    checked(sqlite3_bind_int(row.get(), 1, current_wallet_id_), SQLITE_OK);
                    checked(sqlite3_bind_text(row.get(), 2, txid.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    checked(sqlite3_bind_int64(row.get(), 3, vout), SQLITE_OK);
                    checked(sqlite3_bind_text(row.get(), 4, address.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    checked(sqlite3_bind_int64(row.get(), 5, output.value_una), SQLITE_OK);
                    checked(sqlite3_bind_text(row.get(), 6, script.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    checked(sqlite3_bind_int64(row.get(), 7, height), SQLITE_OK);
                    checked(sqlite3_bind_int(row.get(), 8, coinbase ? 1 : 0), SQLITE_OK);
                    checked(sqlite3_bind_int64(row.get(), 9, std::time(nullptr)), SQLITE_OK);
                    checked(sqlite3_step(row.get()), SQLITE_DONE);
                }
                if (!coinbase) {
                    for (const auto& input : ins) {
                        const auto previous = input.txid.AsUint256().GetHex();
                        auto owned = prepare("SELECT address,amount FROM utxos WHERE wallet_id=? AND txid=? AND vout=? AND is_spent=0");
                        checked(sqlite3_bind_int(owned.get(), 1, current_wallet_id_), SQLITE_OK);
                        checked(sqlite3_bind_text(owned.get(), 2, previous.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                        checked(sqlite3_bind_int64(owned.get(), 3, input.vout), SQLITE_OK);
                        const int found = sqlite3_step(owned.get());
                        if (found == SQLITE_ROW) {
                            const auto* address = reinterpret_cast<const char*>(sqlite3_column_text(owned.get(), 0));
                            const auto amount = sqlite3_column_int64(owned.get(), 1);
                            if (!address || sqlite3_column_type(owned.get(), 1) != SQLITE_INTEGER || amount < 0)
                                throw std::runtime_error("Block rescan owned history input malformed");
                            spends_owned = true;
                            accumulate(address, -amount);
                            checked(sqlite3_step(owned.get()), SQLITE_DONE);
                        } else checked(found, SQLITE_DONE);
                        auto row = prepare(R"(
                            UPDATE utxos SET is_spent=1,spent_txid=?,spent_height=?
                            WHERE wallet_id=? AND txid=? AND vout=? AND is_spent=0
                        )");
                        checked(sqlite3_bind_text(row.get(), 1, txid.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                        checked(sqlite3_bind_int64(row.get(), 2, height), SQLITE_OK);
                        checked(sqlite3_bind_int(row.get(), 3, current_wallet_id_), SQLITE_OK);
                        checked(sqlite3_bind_text(row.get(), 4, previous.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                        checked(sqlite3_bind_int64(row.get(), 5, input.vout), SQLITE_OK);
                        checked(sqlite3_step(row.get()), SQLITE_DONE);
                    }
                }
                // Keep originating sends/self-transfers and their labels/amounts.
                // A restored wallet without that record gets the aggregate owned
                // net change, rather than a false incoming payment for change.
                if (spends_owned) {
                    auto existing = prepare("SELECT 1 FROM transactions WHERE wallet_id=? AND txid=? LIMIT 1");
                    checked(sqlite3_bind_int(existing.get(), 1, current_wallet_id_), SQLITE_OK);
                    checked(sqlite3_bind_text(existing.get(), 2, txid.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    const int found = sqlite3_step(existing.get());
                    if (found == SQLITE_ROW) {
                        activity.clear();
                        auto confirm = prepare("UPDATE transactions SET height=?,confirmations=? WHERE wallet_id=? AND txid=?");
                        checked(sqlite3_bind_int64(confirm.get(), 1, height), SQLITE_OK);
                        checked(sqlite3_bind_int64(confirm.get(), 2, uint64_t(tip_height)-height+1), SQLITE_OK);
                        checked(sqlite3_bind_int(confirm.get(), 3, current_wallet_id_), SQLITE_OK);
                        checked(sqlite3_bind_text(confirm.get(), 4, txid.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                        checked(sqlite3_step(confirm.get()), SQLITE_DONE);
                    } else {
                        checked(found, SQLITE_DONE);
                        int64_t net = 0;
                        for (const auto& [address, amount] : activity) {
                            if ((amount > 0 && net > INT64_MAX-amount) || (amount < 0 && net < INT64_MIN-amount))
                                throw std::runtime_error("Block rescan net history amount out of range");
                            net += amount;
                        }
                        const auto address = activity.begin()->first;
                        activity.clear();activity.emplace(address, net);
                    }
                }
                // History shares the transaction with coins/progress. Preserve
                // records outside this scan; this is not complete key discovery.
                for (const auto& [address, amount] : activity) {
                    const std::string category = coinbase ? "generate" : amount < 0 ? "send" : "receive";
                    std::string recovered_label;
                    if(prepared&&prepared->snapshot_ && amount>=0) {
                        for(const auto& alias:obsolete_receipt_addresses[address]) {
                            if(alias.empty()||alias==address)continue;
                            auto old=prepare("SELECT label FROM transactions WHERE wallet_id=? AND txid=? AND address=? AND category=? AND is_coinbase=? AND amount>=0");
                            checked(sqlite3_bind_int(old.get(),1,current_wallet_id_),SQLITE_OK);
                            checked(sqlite3_bind_text(old.get(),2,txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                            checked(sqlite3_bind_text(old.get(),3,alias.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                            checked(sqlite3_bind_text(old.get(),4,category.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                            checked(sqlite3_bind_int(old.get(),5,coinbase?1:0),SQLITE_OK);
                            int rc;
                            while((rc=sqlite3_step(old.get()))==SQLITE_ROW) {
                                const auto* label=reinterpret_cast<const char*>(sqlite3_column_text(old.get(),0));
                                if(recovered_label.empty()&&label)recovered_label=label;
                            }
                            checked(rc,SQLITE_DONE);
                            auto remove=prepare("DELETE FROM transactions WHERE wallet_id=? AND txid=? AND address=? AND category=? AND is_coinbase=? AND amount>=0");
                            checked(sqlite3_bind_int(remove.get(),1,current_wallet_id_),SQLITE_OK);
                            checked(sqlite3_bind_text(remove.get(),2,txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                            checked(sqlite3_bind_text(remove.get(),3,alias.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                            checked(sqlite3_bind_text(remove.get(),4,category.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                            checked(sqlite3_bind_int(remove.get(),5,coinbase?1:0),SQLITE_OK);
                            checked(sqlite3_step(remove.get()),SQLITE_DONE);
                        }
                    }
                    auto history = prepare(R"(
                        INSERT INTO transactions(wallet_id,txid,address,amount,confirmations,category,label,time,is_coinbase,height)
                        VALUES(?,?,?,?,?,?,?,?,?,?)
                        ON CONFLICT DO UPDATE SET
                            amount=excluded.amount,confirmations=excluded.confirmations,
                            category=excluded.category,time=excluded.time,
                            label=COALESCE(NULLIF(transactions.label,''),excluded.label),
                            is_coinbase=excluded.is_coinbase,height=excluded.height
                    )");
                    checked(sqlite3_bind_int(history.get(), 1, current_wallet_id_), SQLITE_OK);
                    checked(sqlite3_bind_text(history.get(), 2, txid.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    checked(sqlite3_bind_text(history.get(), 3, address.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    checked(sqlite3_bind_double(history.get(), 4, static_cast<double>(amount) / ConsensusSubsidy::UNA_PER_DIN), SQLITE_OK);
                    checked(sqlite3_bind_int64(history.get(), 5, uint64_t(tip_height)-height+1), SQLITE_OK);
                    checked(sqlite3_bind_text(history.get(), 6, category.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    checked(sqlite3_bind_text(history.get(), 7, recovered_label.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
                    checked(sqlite3_bind_int64(history.get(), 8, block_time), SQLITE_OK);
                    checked(sqlite3_bind_int(history.get(), 9, coinbase ? 1 : 0), SQLITE_OK);
                    checked(sqlite3_bind_int64(history.get(), 10, height), SQLITE_OK);
                    checked(sqlite3_step(history.get()), SQLITE_DONE);

                }
            }
            std::string error;
            // A transparent snapshot baseline does not qualify legacy shielded
            // discovery. Keep that consumer on the existing archival path only.
            // A typed block cannot hold a transaction of the old shielded pool.
            if (block && !(prepared&&prepared->snapshot_) && !wallet::shielded_ops::RescanConfirmedBlock(*this, height, block->vtx, &error))
                throw std::runtime_error("Block rescan shielded consumer failed: " + error);
            if ((cursor - start_height + 1) % 100 == 0 || height == tip_height) {
                auto progress = prepare(R"(
                    INSERT INTO sync_meta(id,last_scanned_height,birth_height,scan_complete) VALUES(1,?,?,?)
                    ON CONFLICT(id) DO UPDATE SET last_scanned_height=excluded.last_scanned_height,
                        birth_height=excluded.birth_height,scan_complete=excluded.scan_complete
                )");
                checked(sqlite3_bind_int64(progress.get(), 1, height), SQLITE_OK);
                checked(sqlite3_bind_int(progress.get(), 2, start_height), SQLITE_OK);
                checked(sqlite3_bind_int(progress.get(), 3, height == tip_height ? 1 : 0), SQLITE_OK);
                checked(sqlite3_step(progress.get()), SQLITE_DONE);
                if (sqlite3_changes(db_) != 1) throw std::runtime_error("Block rescan progress not stored");
            }
        }
        // Reserve memory publication ownership before committing the durable
        // tip. Nothing fallible remains between COMMIT and height publication.
        height_lock.lock();
        auto persisted_tip = prepare("INSERT INTO tip(rowid,height) VALUES(1,?) ON CONFLICT(rowid) DO UPDATE SET height=excluded.height");
        checked(sqlite3_bind_int64(persisted_tip.get(), 1, tip_height), SQLITE_OK);
        checked(sqlite3_step(persisted_tip.get()), SQLITE_DONE);
        if (sqlite3_changes(db_) != 1) throw std::runtime_error("Block rescan tip not stored");
        if(prepared&&prepared->snapshot_){
            auto progress=prepare("INSERT INTO sync_meta(id,last_scanned_height,birth_height,scan_complete) VALUES(1,?,?,1) ON CONFLICT(id) DO UPDATE SET last_scanned_height=excluded.last_scanned_height,birth_height=excluded.birth_height,scan_complete=1");
            checked(sqlite3_bind_int64(progress.get(),1,tip_height),SQLITE_OK);
            checked(sqlite3_bind_int64(progress.get(),2,prepared->first_height_),SQLITE_OK);
            checked(sqlite3_step(progress.get()),SQLITE_DONE);
            if(sqlite3_changes(db_)!=1)throw std::runtime_error("Recovery progress row unavailable");
            exec(db_,"CREATE TABLE IF NOT EXISTS wallet_snapshot_recovered_blocks(height INTEGER PRIMARY KEY,hash TEXT NOT NULL)");
            exec(db_,"DELETE FROM wallet_snapshot_recovered_blocks");
            const auto stamp=[&](uint32_t height,const uint256& hash){
                auto row=prepare("INSERT INTO wallet_snapshot_recovered_blocks VALUES(?,?)");const auto hex=hash.GetHex();
                checked(sqlite3_bind_int64(row.get(),1,height),SQLITE_OK);checked(sqlite3_bind_text(row.get(),2,hex.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
                checked(sqlite3_step(row.get()),SQLITE_DONE);
            };
            stamp(prepared->snapshot_->height,prepared->snapshot_->base);
            for(size_t i=0;i<prepared->blocks_.size();++i)stamp(prepared->first_height_+uint32_t(i),prepared->blocks_[i].GetHash());
            for(const auto& applied:prepared->typed_tail_)stamp(applied.height,applied.hash);
            std::map<std::vector<uint8_t>,std::string> paths;
            {auto rows=prepare("SELECT script_pubkey,path FROM watch_scripts");int rc;
             while((rc=sqlite3_step(rows.get()))==SQLITE_ROW){const auto* data=static_cast<const uint8_t*>(sqlite3_column_blob(rows.get(),0));
                const int size=sqlite3_column_bytes(rows.get(),0);const auto* path=reinterpret_cast<const char*>(sqlite3_column_text(rows.get(),1));
                if(!data||size<=0||!path)throw std::runtime_error("Recovery index watch ownership unavailable");
                paths.emplace(std::vector<uint8_t>(data,data+size),path);}
             checked(rc,SQLITE_DONE);}
            std::vector<dinero::WalletUTXO> coins;
            {auto rows=prepare("SELECT txid,vout,amount,script_pubkey,height,is_coinbase,is_spent,spent_height FROM utxos WHERE wallet_id=?");
             checked(sqlite3_bind_int(rows.get(),1,current_wallet_id_),SQLITE_OK);int rc;
             while((rc=sqlite3_step(rows.get()))==SQLITE_ROW){
                const auto text=[&](int n){const auto* v=reinterpret_cast<const char*>(sqlite3_column_text(rows.get(),n));
                    if(!v)throw std::runtime_error("Recovery wallet coin unavailable");return std::string(v);};
                uint256 hash;std::vector<uint8_t> script;
                if(!uint256::FromHex(text(0),hash)||!util::unhex(text(3),script)||!paths.contains(script))
                    throw std::runtime_error("Recovery coin ownership cannot be reconciled");
                if(sqlite3_column_int(rows.get(),6)&&sqlite3_column_type(rows.get(),7)==SQLITE_NULL)continue;
                dinero::WalletUTXO coin(TxId(hash),uint32_t(sqlite3_column_int64(rows.get(),1)),
                    AmountUna::Una(uint64_t(sqlite3_column_int64(rows.get(),2))),script,paths.at(script),sqlite3_column_int(rows.get(),4),sqlite3_column_int(rows.get(),5)!=0);
                if(sqlite3_column_int(rows.get(),6))coin.spend_height=sqlite3_column_int(rows.get(),7);
                coins.push_back(std::move(coin));
             }checked(rc,SQLITE_DONE);}
            // Same ordered two-store convention as WalletWorker: index commits
            // first; no wallet completion/history is published if either fails.
            utxo_index_->ApplyAtomically([&]{
                for(const auto& old:utxo_index_->GetUnspentUTXOs())if(paths.contains(old.spk))
                    if(!utxo_index_->DeleteUTXO(old.txid,old.vout))throw std::runtime_error("Recovery old index row removal failed");
                for(const auto& coin:coins){
                    const auto old=utxo_index_->GetUTXO(coin.txid,coin.vout);
                    if(old&&(!utxo_index_->DeleteUTXO(coin.txid,coin.vout)))throw std::runtime_error("Recovery index row replacement failed");
                    if(!utxo_index_->AddUTXO(coin))throw std::runtime_error("Recovery index write failed");
                }
            });
        }
        exec(db_, "COMMIT");
        owned_transaction = false;
    } catch (...) {
        if (owned_transaction && !sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        try { throw; }
        catch (const std::exception& e) { WLOG_ERR("Block rescan failed: " + std::string(e.what())); }
        catch (...) { WLOG_ERR("Block rescan failed"); }
        return false;
    }
    current_blockchain_height_ = tip_height;
    height_lock.unlock();
    height_cv_.notify_all();
    return true;
}

std::vector<WalletManager::WalletUTXO> WalletManager::ReadSnapshotCandidatesOwned() const {
    if(!db_||!database_leases_||current_wallet_id_<=0)throw std::runtime_error("Snapshot candidate wallet owner unavailable");
    IssuedStatement exists(db_,"SELECT 1 FROM sqlite_schema WHERE type='table' AND name='wallet_snapshot_candidates'");
    const int present=sqlite3_step(exists.value.get());
    if(present==SQLITE_DONE)return {};
    IssuanceCheck(db_,present,SQLITE_ROW);exists.Done();
    IssuedStatement rows(db_,"SELECT version,txid,vout,amount,script_pubkey,created_height,is_coinbase,base_height,base_block,source_root,network,genesis FROM wallet_snapshot_candidates WHERE wallet_id=? ORDER BY txid,vout");
    rows.Int(1,current_wallet_id_);std::vector<WalletUTXO> result;size_t bytes=0;int rc;
    std::set<std::pair<std::string,uint32_t>> seen;
    const auto text=[&](int n,size_t max){
        auto* q=rows.value.get();const auto* p=static_cast<const char*>(sqlite3_column_blob(q,n));const int size=sqlite3_column_bytes(q,n);
        if(sqlite3_column_type(q,n)!=SQLITE_TEXT||!p||size<=0||size>int(max)||std::memchr(p,0,size))
            throw std::runtime_error("Snapshot candidate text malformed");
        return std::string(p,size);
    };
    const auto number=[&](int n,int64_t max){
        auto* q=rows.value.get();const auto v=sqlite3_column_int64(q,n);
        if(sqlite3_column_type(q,n)!=SQLITE_INTEGER||v<0||v>max)throw std::runtime_error("Snapshot candidate number malformed");return v;
    };
    const auto hash=[&](int n){const auto s=text(n,64);uint256 value;
        if(s.size()!=64||!uint256::FromHex(s,value)||value.IsNull()||value.GetHex()!=s)throw std::runtime_error("Snapshot candidate hash malformed");return s;};
    while((rc=sqlite3_step(rows.value.get()))==SQLITE_ROW){
        if(result.size()>=65536||number(0,1)!=1)throw std::runtime_error("Snapshot candidate version/capacity invalid");
        WalletUTXO coin{};coin.txid=hash(1);coin.vout=uint32_t(number(2,UINT32_MAX));coin.amount_una=uint64_t(number(3,INT64_MAX));
        coin.script_pubkey=text(4,20000);coin.height=uint32_t(number(5,UINT32_MAX));coin.is_coinbase=number(6,1)!=0;
        const auto base=number(7,UINT32_MAX);(void)hash(8);(void)hash(9);
        std::vector<uint8_t> script;
        (void)PaymentSum(0,coin.amount_una);
        if(!coin.amount_una||coin.height>base||!base||!seen.emplace(coin.txid,coin.vout).second||text(10,16)!=Params().network_id||hash(11)!=Params().genesis_hash||
            !util::unhex(coin.script_pubkey,script)||script.empty()||util::hex(script)!=coin.script_pubkey||
            script.size()>16*1024*1024-bytes)throw std::runtime_error("Snapshot candidate data invalid");
        bytes+=script.size();coin.address=extractAddressFromScript(script);
        coin.amount_din=static_cast<double>(coin.amount_una)/ConsensusSubsidy::UNA_PER_DIN;
        coin.confirmations=0;coin.is_mature=false;coin.spendable=false;coin.is_spent=false;coin.snapshot_candidate=true;
        result.push_back(std::move(coin));
    }
    IssuanceCheck(db_,rc,SQLITE_DONE);return result;
}

int WalletManager::DiscoverSnapshotCandidates(std::span<const UtxoSetEntry> coins,uint32_t height,
        const uint256& base,const std::string& root,uint64_t expected_session){
    auto lease=AcquireDatabaseLease();
    if(!db_||database_leases_!=1||!expected_session||lease->Session()!=expected_session||
        current_wallet_id_<=0||!sqlite3_get_autocommit(db_)||base.IsNull()||!height)return -1;
    const char* phase="unlocked-seed";
    try{
        lease->RequireOrchardWalletReady();
        auto seed=lease->CopyRecoverySeed(expected_session);
        IssuedAddressTransaction transaction(db_);
        phase="unknown-empty-catalog";
        // Do not repair a missing/corrupt catalog, certify a recovered seed or
        // touch any current/retained/archive/pending account owner. This first
        // bounded discovery route requires their original unknown-empty state.
        const auto catalog=wallet::OrchardAccountCatalog::RequireUnknownEmpty(db_,seed->Bytes());
        const auto identity=lease->ReadDeliveryIdentity();(void)identity;
        const auto old=ReadSnapshotCandidatesOwned();(void)old;
        phase="watch-inventory";
        std::set<std::vector<uint8_t>> watched;
        {IssuedStatement scripts(db_,"SELECT script_pubkey FROM watch_scripts");int rc;
         while((rc=sqlite3_step(scripts.value.get()))==SQLITE_ROW){
             const auto* p=static_cast<const uint8_t*>(sqlite3_column_blob(scripts.value.get(),0));const auto n=sqlite3_column_bytes(scripts.value.get(),0);
             if(sqlite3_column_type(scripts.value.get(),0)!=SQLITE_BLOB||!p||n<=0||n>10000||watched.size()>=65536)
                 throw std::runtime_error("Snapshot watch inventory invalid");
             watched.emplace(p,p+n);
         }IssuanceCheck(db_,rc,SQLITE_DONE);}
        phase="candidate-schema";
        exec(db_,"CREATE TABLE IF NOT EXISTS wallet_snapshot_candidates(wallet_id INTEGER NOT NULL,version INTEGER NOT NULL,txid TEXT NOT NULL,vout INTEGER NOT NULL,amount INTEGER NOT NULL,script_pubkey TEXT NOT NULL,created_height INTEGER NOT NULL,is_coinbase INTEGER NOT NULL,base_height INTEGER NOT NULL,base_block TEXT NOT NULL,source_root TEXT NOT NULL,network TEXT NOT NULL,genesis TEXT NOT NULL,PRIMARY KEY(wallet_id,txid,vout))");
        {IssuedStatement cohort(db_,"SELECT base_height,base_block,source_root,network,genesis FROM wallet_snapshot_candidates WHERE wallet_id=?");
         cohort.Int(1,current_wallet_id_);int rc;
         while((rc=sqlite3_step(cohort.value.get()))==SQLITE_ROW){
             auto* q=cohort.value.get();
             const auto same=[&](int n,const std::string& value){const auto* p=sqlite3_column_blob(q,n);return sqlite3_column_type(q,n)==SQLITE_TEXT&&sqlite3_column_bytes(q,n)==int(value.size())&&p&&std::memcmp(p,value.data(),value.size())==0;};
             if(sqlite3_column_type(q,0)!=SQLITE_INTEGER||sqlite3_column_int64(q,0)!=height||!same(1,base.GetHex())||
                 !same(2,root)||!same(3,Params().network_id)||!same(4,Params().genesis_hash))throw std::runtime_error("Snapshot candidate cohort changed");
         }IssuanceCheck(db_,rc,SQLITE_DONE);}
        int count=0;
        phase="owned-records";
        for(const auto& coin:coins){
            if(!watched.contains(coin.script_pubkey))continue;
            if(coin.txid_hex.size()!=64||coin.amount_una==0||coin.amount_una>uint64_t(INT64_MAX)||coin.height>height)
                throw std::runtime_error("Snapshot owned candidate invalid");
            (void)PaymentSum(0,coin.amount_una);
            const auto script=util::hex(coin.script_pubkey);
            const auto key=lease->ResolveSigningKeyInTransaction(script,*seed);
            if(!key||key->script!=coin.script_pubkey)throw std::runtime_error("Snapshot watched script has no authenticated key owner");
            IssuedStatement existing(db_,"SELECT version,amount,script_pubkey,created_height,is_coinbase,base_height,base_block,source_root,network,genesis FROM wallet_snapshot_candidates WHERE wallet_id=? AND txid=? AND vout=?");
            existing.Int(1,current_wallet_id_);existing.Text(2,coin.txid_hex);existing.Int(3,coin.vout);
            const int found=sqlite3_step(existing.value.get());
            if(found==SQLITE_ROW){
                const auto same_number=[&](int n,int64_t value){return sqlite3_column_type(existing.value.get(),n)==SQLITE_INTEGER&&sqlite3_column_int64(existing.value.get(),n)==value;};
                const auto same_text=[&](int n,const std::string& value){const auto* p=sqlite3_column_blob(existing.value.get(),n);return sqlite3_column_type(existing.value.get(),n)==SQLITE_TEXT&&sqlite3_column_bytes(existing.value.get(),n)==int(value.size())&&p&&std::memcmp(p,value.data(),value.size())==0;};
                if(!same_number(0,1)||!same_number(1,coin.amount_una)||!same_text(2,script)||!same_number(3,coin.height)||!same_number(4,coin.is_coinbase)||
                    !same_number(5,height)||!same_text(6,base.GetHex())||!same_text(7,root)||!same_text(8,Params().network_id)||!same_text(9,Params().genesis_hash))
                    throw std::runtime_error("Snapshot candidate conflicts with retained data");
                existing.Done();
            }else{
                IssuanceCheck(db_,found,SQLITE_DONE);
                IssuedStatement put(db_,"INSERT INTO wallet_snapshot_candidates VALUES(?,1,?,?,?,?,?,?,?,?,?,?,?)");
                put.Int(1,current_wallet_id_);put.Text(2,coin.txid_hex);put.Int(3,coin.vout);put.Int(4,coin.amount_una);put.Text(5,script);
                put.Int(6,coin.height);put.Int(7,coin.is_coinbase);put.Int(8,height);put.Text(9,base.GetHex());put.Text(10,root);
                put.Text(11,Params().network_id);put.Text(12,Params().genesis_hash);put.Done(true);
            }
            if(++count>65536)throw std::runtime_error("Snapshot owned candidate capacity exceeded");
        }
        // Full recheck before commit. No scan_meta/tip, ordinary utxos, index
        // coverage, payment owner or Orchard catalog is ever updated here.
        phase="final-catalog-and-commit";
        if(wallet::OrchardAccountCatalog::RequireUnknownEmpty(db_,seed->Bytes())!=catalog)
            throw std::runtime_error("Snapshot candidate catalog changed");
        (void)ReadSnapshotCandidatesOwned();transaction.Commit();return count;
    }catch(...){try{WLOG_WARN(std::string("[Snapshot candidates] Wallet refused at ")+phase);}catch(...){}return -1;}
}

// ============================================================================
// UTXO-set rescan (AssumeUTXO / snapshot bootstrap)
// ============================================================================
// Complements rescanBlockchain(): the block-replay rescan matches outputs from
// block transaction bodies, but a snapshot-bootstrapped node has no pre-snapshot
// block bodies, so coins received before the snapshot height are invisible to
// the wallet. This scans the loaded chainstate UTXO set directly and records any
// coins owned by this wallet, reusing the exact insert logic of rescanBlockchain.
// ============================================================================
int WalletManager::rescanUtxoSet(
    const std::function<void(const std::function<void(const UtxoSetEntry&)>&)>& produce,
    uint32_t snapshot_height) {
    // Pin the selected database for the complete producer/consumer transaction.
    // The producer must already own immutable source data and must not acquire
    // chain locks or wait for another thread that needs this wallet lease.
    std::unique_ptr<DatabaseLease> database_lease;
    try { database_lease = AcquireDatabaseLease(); }
    catch (...) { return -1; }
    if (full_archive_v3_legacy_rescans_disabled_) return -1;
    if (!db_ || current_wallet_id_ == -1) return -1;
    if (!sqlite3_get_autocommit(db_)) return -1; // Never adopt a caller transaction.

    auto checked = [&](int result, int expected) {
        if (result != expected)
            throw std::runtime_error(std::string("Snapshot wallet SQL failed: ") + sqlite3_errmsg(db_));
    };
    using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
    auto prepare = [&](const char* sql) {
        sqlite3_stmt* raw = nullptr;
        const int rc = sqlite3_prepare_v2(db_, sql, -1, &raw, nullptr);
        Statement stmt(raw, sqlite3_finalize);
        checked(rc, SQLITE_OK);
        return stmt;
    };
    auto has_column = [&](const char* table, const char* column) {
        const std::string query = std::string("PRAGMA table_info(") + table + ")";
        auto stmt = prepare(query.c_str());
        bool found = false;
        int rc;
        while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), 1));
            if (name && std::string_view(name) == column) found = true;
        }
        checked(rc, SQLITE_DONE);
        return found;
    };
    int recorded = 0;
    bool owned_transaction = false;
    // Reserve publication ownership before COMMIT; no fallible SQL or lock
    // acquisition may turn a committed import into an apparent failed import.
    std::unique_lock<std::mutex> height_lock(height_mu_, std::defer_lock);
    uint32_t published_height = 0;
    try {
        exec(db_, "PRAGMA synchronous=FULL");
        {
            auto policy = prepare("PRAGMA synchronous");
            checked(sqlite3_step(policy.get()), SQLITE_ROW);
            if (sqlite3_column_int(policy.get(), 0) != 2)
                throw std::runtime_error("Snapshot wallet durability unavailable");
            checked(sqlite3_step(policy.get()), SQLITE_DONE);
        }
        exec(db_, "BEGIN IMMEDIATE");
        owned_transaction = true;
        std::set<std::vector<uint8_t>> watch_scripts;
        {
            auto stmt = prepare("SELECT script_pubkey FROM watch_scripts");
            int rc;
            while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
                const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(stmt.get(), 0));
                const int size = sqlite3_column_bytes(stmt.get(), 0);
                if (sqlite3_column_type(stmt.get(), 0) != SQLITE_BLOB || !bytes || size <= 0)
                    throw std::runtime_error("Snapshot wallet watch script unavailable");
                watch_scripts.emplace(bytes, bytes + size);
            }
            checked(rc, SQLITE_DONE);
        }
        if (!has_column("utxos", "snapshot_anchored"))
            exec(db_, "ALTER TABLE utxos ADD COLUMN snapshot_anchored INTEGER NOT NULL DEFAULT 0");
        // Per-coin sink: identical insert path to rescanBlockchain (hex-encode the
        // scriptPubKey, extractAddressFromScript, upsert INTO utxos).
        auto sink = [&](const UtxoSetEntry& e) {
            if (watch_scripts.find(e.script_pubkey) == watch_scripts.end()) {
                return;  // not ours
            }

            if (e.height > snapshot_height || e.amount_una > uint64_t(INT64_MAX) ||
                e.txid_hex.size() != 64 || e.txid_hex.find_first_not_of("0123456789abcdef") != std::string::npos)
                throw std::runtime_error("Snapshot owned coin fields are out of range");
            std::string script_pubkey_hex;
            script_pubkey_hex.reserve(e.script_pubkey.size() * 2);
            static constexpr char kHex[] = "0123456789abcdef";
            for (uint8_t b : e.script_pubkey) {
                script_pubkey_hex.push_back(kHex[(b >> 4) & 0x0F]);
                script_pubkey_hex.push_back(kHex[b & 0x0F]);
            }

            std::string address = extractAddressFromScript(e.script_pubkey);
            if (address.empty()) {
                // Preserve row integrity even for unknown script templates.
                address = "script:" + script_pubkey_hex.substr(0, 16);
            }

            // A coin present in the snapshot UTXO set is UNSPENT by definition. If a
            // row already exists (e.g. the wallet's block-replay history, or a prior
            // failed block-rescan that wrongly flagged it is_spent=1), an INSERT OR
            // IGNORE would leave the stale is_spent intact and the balance reads 0.
            // Upsert instead: un-spend the row and refresh authoritative fields.
            // Coinbase maturity is judged against the snapshot base height.
            int is_mature = 1;
            if (e.is_coinbase && uint64_t(snapshot_height) < uint64_t(e.height) + 100) {
                is_mature = 0;
            }

            const char* insert_sql = R"(
                INSERT INTO utxos
                (wallet_id, txid, vout, address, amount, script_pubkey, height, is_coinbase, is_spent, is_mature, snapshot_anchored, created_at)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, 0, ?, 1, ?)
                ON CONFLICT DO UPDATE SET
                    is_spent = 0,
                    spent_txid = NULL,
                    spent_height = NULL,
                    wallet_id = excluded.wallet_id,
                    amount = excluded.amount,
                    script_pubkey = excluded.script_pubkey,
                    height = excluded.height,
                    is_coinbase = excluded.is_coinbase,
                    is_mature = excluded.is_mature,
                    snapshot_anchored = 1
            )";

            auto statement = prepare(insert_sql);
            auto* stmt = statement.get();

            int bind_index = 1;
            checked(sqlite3_bind_int(stmt, bind_index++, current_wallet_id_), SQLITE_OK);
            checked(sqlite3_bind_text(stmt, bind_index++, e.txid_hex.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
            checked(sqlite3_bind_int64(stmt, bind_index++, e.vout), SQLITE_OK);
            checked(sqlite3_bind_text(stmt, bind_index++, address.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
            checked(sqlite3_bind_int64(stmt, bind_index++, static_cast<int64_t>(e.amount_una)), SQLITE_OK);
            checked(sqlite3_bind_text(stmt, bind_index++, script_pubkey_hex.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
            checked(sqlite3_bind_int64(stmt, bind_index++, e.height), SQLITE_OK);
            checked(sqlite3_bind_int(stmt, bind_index++, e.is_coinbase ? 1 : 0), SQLITE_OK);
            checked(sqlite3_bind_int(stmt, bind_index++, is_mature), SQLITE_OK);
            checked(sqlite3_bind_int64(stmt, bind_index++, std::time(nullptr)), SQLITE_OK);

            checked(sqlite3_step(stmt), SQLITE_DONE);
            if (sqlite3_changes(db_) > 0) {
                if (recorded == INT_MAX) throw std::runtime_error("Snapshot owned coin count exceeded");
                ++recorded;
            }
        };
        produce(sink);
        height_lock.lock();
        published_height = std::max(current_blockchain_height_, snapshot_height);
        {
            auto progress = prepare("UPDATE sync_meta SET last_scanned_height=? WHERE id=1");
            checked(sqlite3_bind_int64(progress.get(), 1, snapshot_height), SQLITE_OK);
            checked(sqlite3_step(progress.get()), SQLITE_DONE);
            if (sqlite3_changes(db_) != 1)
                throw std::runtime_error("Snapshot wallet progress row unavailable");
        }
        if (snapshot_height > current_blockchain_height_) {
            auto tip = prepare("INSERT INTO tip(rowid,height) VALUES(1,?) ON CONFLICT(rowid) DO UPDATE SET height=excluded.height");
            checked(sqlite3_bind_int64(tip.get(), 1, published_height), SQLITE_OK);
            checked(sqlite3_step(tip.get()), SQLITE_DONE);
            // Keep the existing ordinary-wallet display maturity/confirmation
            // rules, but stage them with the imported coins and progress.
            const bool scoped = has_column("transactions", "wallet_id");
            if (has_column("transactions", "height") && has_column("transactions", "confirmations")) {
                auto tx = prepare(scoped
                    ? "UPDATE transactions SET confirmations=CASE WHEN ? >= height THEN ?-height+1 ELSE confirmations END WHERE height>0 AND wallet_id=?"
                    : "UPDATE transactions SET confirmations=CASE WHEN ? >= height THEN ?-height+1 ELSE confirmations END WHERE height>0");
                checked(sqlite3_bind_int64(tx.get(), 1, published_height), SQLITE_OK);
                checked(sqlite3_bind_int64(tx.get(), 2, published_height), SQLITE_OK);
                if (scoped) checked(sqlite3_bind_int(tx.get(), 3, current_wallet_id_), SQLITE_OK);
                checked(sqlite3_step(tx.get()), SQLITE_DONE);
            }
            auto maturity = prepare("UPDATE utxos SET is_mature=CASE WHEN is_coinbase=0 OR ?-height+1>=100 THEN 1 ELSE 0 END WHERE wallet_id=? AND is_spent=0");
            checked(sqlite3_bind_int64(maturity.get(), 1, published_height), SQLITE_OK);
            checked(sqlite3_bind_int(maturity.get(), 2, current_wallet_id_), SQLITE_OK);
            checked(sqlite3_step(maturity.get()), SQLITE_DONE);
        }
        exec(db_, "COMMIT");
        owned_transaction = false;
    } catch (...) {
        if (owned_transaction && !sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        return -1;
    }
    current_blockchain_height_ = published_height;
    height_lock.unlock();
    height_cv_.notify_all();
    return recorded;
}

void WalletManager::loadBlockchainHeight() {
    if (!db_) {
        WLOG_WARN("Cannot load blockchain height: database not initialized");
        return;
    }

    sqlite3_stmt* stmt;
    const char* sql = "SELECT height FROM tip LIMIT 1";

    WLOG_INFO("Loading blockchain height from tip table...");

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            current_blockchain_height_ = sqlite3_column_int(stmt, 0);
            WLOG_INFO("Loaded blockchain height from database: " + std::to_string(current_blockchain_height_));
        } else {
            WLOG_WARN("No height found in tip table, using default 0");
            current_blockchain_height_ = 0;
        }
        sqlite3_finalize(stmt);
    } else {
        WLOG_ERR("Failed to prepare tip table query: " + std::string(sqlite3_errmsg(db_)));
        current_blockchain_height_ = 0;
    }
}

void WalletManager::persistTipHeight(uint32_t height) {
    if (!db_) return;
    sqlite3_stmt* stmt;
    const char* sql = "INSERT OR REPLACE INTO tip (rowid, height) VALUES (1, ?)";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, static_cast<int>(height));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

void WalletManager::persistScanHeight(uint32_t height) {
    if (!db_) return;
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "UPDATE sync_meta SET last_scanned_height = ? WHERE id = 1";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, static_cast<int>(height));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

void WalletManager::runHealthCheck() {
    if (!db_) {
        WLOG_ERR("Health check failed: database not initialized");
        return;
    }

    // Run PRAGMA quick_check for fast integrity verification
    sqlite3_stmt* stmt;
    const char* sql = "PRAGMA quick_check";

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char* result = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            if (result && std::string(result) == "ok") {
                WLOG_INFO("Database health check passed: " + std::string(result));
            } else {
                WLOG_ERR("Database health check failed: " + std::string(result ? result : "unknown"));
            }
        } else {
            WLOG_ERR("Database health check failed: no result");
        }
        sqlite3_finalize(stmt);
    } else {
        WLOG_ERR("Database health check failed: " + std::string(sqlite3_errmsg(db_)));
    }
}

std::string WalletManager::runIntegrityCheck() {
    if (!db_) {
        return "Database not initialized";
    }

    // Run PRAGMA integrity_check for comprehensive verification
    sqlite3_stmt* stmt;
    const char* sql = "PRAGMA integrity_check";

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        std::string result;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char* row = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            if (row) {
                if (!result.empty()) result += "\n";
                result += std::string(row);
            }
        }
        sqlite3_finalize(stmt);
        return result.empty() ? "No integrity check results" : result;
    } else {
        return "Integrity check failed: " + std::string(sqlite3_errmsg(db_));
    }
}

uint32_t WalletManager::getBlocksUntilMature(uint32_t utxo_height) const {
    if (utxo_height > current_blockchain_height_) {
        return 100; // UTXO from future block
    }
    
    uint32_t confirmations = current_blockchain_height_ - utxo_height + 1;
    if (confirmations >= 100) {
        return 0; // Already mature
    }
    
    return 100 - confirmations;
}

void WalletManager::checkFilePermissions() {
#ifdef _WIN32
    // File permissions (mode_t, chmod, umask) are POSIX-only.
    // Windows uses ACLs; skip permission enforcement on Windows.
    return;
#else
    if (!db_) {
        WLOG_WARN("Cannot check file permissions: database not initialized");
        return;
    }

    // Get database file path
    const char* db_path = sqlite3_db_filename(db_, "main");
    if (!db_path) {
        WLOG_WARN("Cannot get database file path for permission check");
        return;
    }

    std::filesystem::path db_file_path(db_path);
    std::filesystem::path db_dir = db_file_path.parent_path();

    bool adjusted = false;
    std::string perm_error;

    if (!EnsurePathPermissions(db_dir, 0700, &adjusted, &perm_error)) {
        throw std::runtime_error("Wallet directory permission enforcement failed: " + perm_error);
    }
    if (adjusted) {
        WLOG_WARN("Auto-corrected wallet directory permissions to 0700: " + db_dir.string());
    }

    adjusted = false;
    if (!EnsurePathPermissions(db_file_path, 0600, &adjusted, &perm_error)) {
        throw std::runtime_error("Wallet DB file permission enforcement failed: " + perm_error);
    }
    if (adjusted) {
        WLOG_WARN("Auto-corrected wallet database permissions to 0600: " + db_file_path.string());
    }

    for (const char* suffix : {"-wal", "-shm"}) {
        std::filesystem::path sidecar = db_file_path.string() + suffix;
        if (!std::filesystem::exists(sidecar)) {
            continue;
        }

        adjusted = false;
        if (!EnsurePathPermissions(sidecar, 0600, &adjusted, &perm_error)) {
            throw std::runtime_error("Wallet sidecar permission enforcement failed: " + perm_error);
        }
        if (adjusted) {
            WLOG_WARN("Auto-corrected wallet sidecar permissions to 0600: " + sidecar.string());
        }
    }
#endif // !_WIN32
}

void WalletManager::validateSchemaVersion() {
    if (!db_) {
        WLOG_ERR("Schema validation failed: database not initialized");
        return;
    }

    int db_version = getUserVersion(db_);
    int compiled_version = 7;  // SCHEMA_REV - Nov 2025: HD wallet + full BIP84 support

    if (db_version != compiled_version) {
        std::string error_msg = "Schema version mismatch: database=" + std::to_string(db_version) + 
                               ", compiled=" + std::to_string(compiled_version) + 
                               ". Use -allow-unsafe-db-mismatch to override (NOT RECOMMENDED)";
        
        WLOG_ERR(error_msg);
        
        // Check for override flag (would need to be passed from main)
        // For now, just log the error and continue
        WLOG_WARN("Continuing with schema mismatch - this may cause data corruption");
    } else {
        WLOG_INFO("Schema version validation passed: " + std::to_string(db_version));
    }
}

void WalletManager::updateUTXOMaturity() {
    if (!db_ || current_wallet_id_ == -1) {
        return;
    }
    
    // Update tip table with current blockchain height
    sqlite3_stmt* tip_stmt;
    const char* tip_sql = "INSERT OR REPLACE INTO tip (rowid, height) VALUES (1, ?)";
    int rc = sqlite3_prepare_v2(db_, tip_sql, -1, &tip_stmt, nullptr);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int(tip_stmt, 1, current_blockchain_height_);
        sqlite3_step(tip_stmt);
        sqlite3_finalize(tip_stmt);
    }

    if (columnExists(db_, "transactions", "height") &&
        columnExists(db_, "transactions", "confirmations")) {
        const bool tx_has_wallet_id = columnExists(db_, "transactions", "wallet_id");
        sqlite3_stmt* tx_stmt = nullptr;
        const char* tx_sql_with_wallet = R"(
            UPDATE transactions
            SET confirmations = CASE
                WHEN height > 0 AND ? >= height THEN ? - height + 1
                ELSE confirmations
            END
            WHERE wallet_id = ? AND height > 0
        )";
        const char* tx_sql_no_wallet = R"(
            UPDATE transactions
            SET confirmations = CASE
                WHEN height > 0 AND ? >= height THEN ? - height + 1
                ELSE confirmations
            END
            WHERE height > 0
        )";

        if (sqlite3_prepare_v2(db_, tx_has_wallet_id ? tx_sql_with_wallet : tx_sql_no_wallet,
                               -1, &tx_stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(tx_stmt, 1, current_blockchain_height_);
            sqlite3_bind_int(tx_stmt, 2, current_blockchain_height_);
            if (tx_has_wallet_id) {
                sqlite3_bind_int(tx_stmt, 3, current_wallet_id_);
            }
            sqlite3_step(tx_stmt);
            sqlite3_finalize(tx_stmt);
        }
    }
    
    // Per-wallet schema computes maturity dynamically in read-paths and may not
    // persist an `is_mature` column. Skip legacy UPDATE when column is absent.
    if (!columnExists(db_, "utxos", "is_mature")) {
        return;
    }

    // Legacy schema compatibility: some databases still include wallet_id.
    const bool has_wallet_id = columnExists(db_, "utxos", "wallet_id");

    // Update is_mature for coinbase UTXOs based on current blockchain height.
    sqlite3_stmt* stmt;
    const char* sql_with_wallet = R"(
        UPDATE utxos 
        SET is_mature = CASE 
            WHEN is_coinbase = 1 AND (? - height + 1) >= 100 THEN 1
            WHEN is_coinbase = 0 THEN 1
            ELSE 0
        END
        WHERE wallet_id = ? AND is_spent = 0
    )";
    const char* sql_no_wallet = R"(
        UPDATE utxos 
        SET is_mature = CASE 
            WHEN is_coinbase = 1 AND (? - height + 1) >= 100 THEN 1
            WHEN is_coinbase = 0 THEN 1
            ELSE 0
        END
        WHERE is_spent = 0
    )";
    
    rc = sqlite3_prepare_v2(db_, has_wallet_id ? sql_with_wallet : sql_no_wallet, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return;
    }
    
    sqlite3_bind_int(stmt, 1, current_blockchain_height_);
    if (has_wallet_id) {
        sqlite3_bind_int(stmt, 2, current_wallet_id_);
    }
    
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

bool WalletManager::addUTXO(const std::string& txid, int vout, int64_t amount,
                           const std::string& address, const std::string& script_pubkey,
                           int height, bool is_coinbase) {
    if (!db_ || current_wallet_id_ == -1) {
        WLOG_ERR("[addUTXO] ❌ No wallet selected (current_wallet_id_ == -1)");
        return false;
    }
    WLOG_INFO("[addUTXO] Attempting to add UTXO " + txid + ":" + std::to_string(vout) + " to wallet_id=" + std::to_string(current_wallet_id_));

    sqlite3_stmt* stmt;
    const char* sql = R"(
        INSERT INTO utxos
        (wallet_id, txid, vout, address, amount, script_pubkey, height, is_coinbase, is_spent, created_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, 0, ?)
        ON CONFLICT DO UPDATE SET
            address=excluded.address, amount=excluded.amount,
            script_pubkey=excluded.script_pubkey, height=excluded.height,
            is_coinbase=excluded.is_coinbase
        WHERE utxos.wallet_id=excluded.wallet_id
          AND utxos.txid=excluded.txid AND utxos.vout=excluded.vout
    )";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        WLOG_ERR("[addUTXO] ❌ SQL prepare failed: " + std::string(sqlite3_errmsg(db_)) + " (rc=" + std::to_string(rc) + ")");
        return false;
    }
    WLOG_INFO("[addUTXO] SQL prepared successfully, binding parameters...");

    int bind_index = 1;
    sqlite3_bind_int(stmt, bind_index++, current_wallet_id_);
    sqlite3_bind_text(stmt, bind_index++, txid.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, bind_index++, vout);
    sqlite3_bind_text(stmt, bind_index++, address.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, bind_index++, amount);
    sqlite3_bind_text(stmt, bind_index++, script_pubkey.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, bind_index++, height);
    sqlite3_bind_int(stmt, bind_index++, is_coinbase ? 1 : 0);
    sqlite3_bind_int64(stmt, bind_index++, std::time(nullptr));
    
    rc = sqlite3_step(stmt);
    const int changed = sqlite3_changes(db_);
    sqlite3_finalize(stmt);

    if (rc == SQLITE_DONE && changed == 1) {
        WLOG_INFO("[addUTXO] ✅ Successfully added UTXO " + txid + ":" + std::to_string(vout));
        return true;
    } else {
        WLOG_ERR("[addUTXO] ❌ Failed to add UTXO " + txid + ":" + std::to_string(vout) +
                  " - SQLite error: " + std::string(sqlite3_errmsg(db_)) + " (rc=" + std::to_string(rc) + ")");
        return false;
    }
}

bool WalletManager::spendUTXO(const std::string& txid, int vout) {
    if (current_wallet_id_ == -1) {
        return false;
    }

    sqlite3_stmt* stmt;
    // Note: Per-wallet database - no wallet_id column needed
    const char* sql = "UPDATE utxos SET is_spent = 1 WHERE txid = ? AND vout = ?";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(stmt, 1, txid.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, vout);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    return rc == SQLITE_DONE;
}

// Phase 4B: Remove UTXO from database (for reorg rollback)
bool WalletManager::removeUTXO(const std::string& txid, int vout) {
    if (current_wallet_id_ == -1) {
        return false;
    }

    sqlite3_stmt* stmt;
    // Note: Per-wallet database - no wallet_id column needed
    const char* sql = "DELETE FROM utxos WHERE txid = ? AND vout = ?";

    int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(stmt, 1, txid.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, vout);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    return rc == SQLITE_DONE;
}

// ═══════════════════════════════════════════════════════════════
// Phase 3: HD Wallet Private Key Derivation - WalletManager Integration
// ═══════════════════════════════════════════════════════════════

std::optional<std::vector<uint8_t>> WalletManager::deriveKeyForScriptPubKey(const std::string& script_pubkey) {
    return deriveKeyForScriptPubKeyOwned(script_pubkey,nullptr);
}

std::optional<SigningKey> WalletManager::resolveSigningKeyForScriptPubKey(const std::string& script_pubkey) {
    std::vector<uint8_t> script;
    if(!util::unhex(script_pubkey,script) || script.empty())return std::nullopt;
    auto policy=script.size()==34 && script[0]==0x51 && script[1]==0x20
        ?SigningKeyPolicy::TaprootCanonical:SigningKeyPolicy::Untweaked;
    auto key=deriveKeyForScriptPubKeyOwned(script_pubkey,&policy);
    if(!key)return std::nullopt;
    return SigningKey(std::move(*key),std::move(script),policy);
}

std::optional<std::vector<uint8_t>> WalletManager::deriveKeyForScriptPubKeyOwned(
    const std::string& script_pubkey,SigningKeyPolicy* policy,bool pinned_signing,bool owned_transaction,
    const CheckedHdAddresses* checked) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    // ⚠️ OWNERSHIP LOGIC - Uses scriptPubKey (consensus data), NOT address (display string)
    // Check if wallet is active and unlocked
    if (!hasActiveWallet()) {
        WLOG_ERR("No active wallet");
        return std::nullopt;
    }

    if (wallet_locked_) {
        WLOG_ERR("Wallet is locked - cannot access private keys");
        return std::nullopt;
    }

    // Descriptor imports carry an internal key, not a BIP32 path. Resolve
    // their durable tuple before the HD cache/fallback can invent authority.
    std::vector<uint8_t> imported_script;
    if (util::unhex(script_pubkey, imported_script) && imported_script.size()==34 &&
        imported_script[0]==0x51 && imported_script[1]==0x20) {
        try {
            auto lease=AcquireDatabaseLease();
            if (!db_ || (owned_transaction ? sqlite3_get_autocommit(db_) : !sqlite3_get_autocommit(db_)) || (recovery_seeds_ && !pinned_signing)) return std::nullopt;
            if(!pinned_signing)checkUnlockTimeout();
            if (wallet_locked_) return std::nullopt;
            // The existing transaction owner also gives all tuple/policy reads
            // one SQLite snapshot. It changes no wallet rows or receipts here.
            std::optional<IssuedAddressTransaction> read;
        if(!owned_transaction)read.emplace(db_);
            const auto text_matches=[](sqlite3_stmt* q,int col,const std::string& expected) {
                if(sqlite3_column_type(q,col)!=SQLITE_TEXT)return false;
                const auto* value=sqlite3_column_text(q,col);
                return value &&
                    sqlite3_column_bytes(q,col)==int(expected.size()) &&
                    std::memcmp(value,expected.data(),expected.size())==0;
            };
            const auto int_matches=[](sqlite3_stmt* q,int col,int expected) {
                return sqlite3_column_type(q,col)==SQLITE_INTEGER && sqlite3_column_int64(q,col)==expected;
            };
            std::array<uint8_t,32> output{};
            std::copy(imported_script.begin()+2,imported_script.end(),output.begin());
            const auto& network=Params().name;
            const auto address=TaprootKeys::CreateTaprootAddress(output,network=="regtest"?"rdin":network=="testnet"?"tdin":"din");
            const auto canonical_script=util::hex(imported_script);
            bool imported=false,has_keys=false;
            if(!checked || checked->imported) {
              IssuedStatement candidate(db_,"SELECT 1 FROM addresses WHERE (address=? OR script_pubkey=?) AND account=-1");
              candidate.Text(1,address);candidate.Text(2,canonical_script);
              int rc;while((rc=sqlite3_step(candidate.value.get()))==SQLITE_ROW)imported=true;
              IssuanceCheck(db_,rc,SQLITE_DONE); }
            { IssuedStatement candidate(db_,"SELECT 1 FROM watch_scripts WHERE script_pubkey=? AND path LIKE 'tr(%'");
              candidate.Blob(1,imported_script.data(),34);
              int rc;while((rc=sqlite3_step(candidate.value.get()))==SQLITE_ROW)imported=true;
              IssuanceCheck(db_,rc,SQLITE_DONE); }
            { IssuedStatement tables(db_,"SELECT 1 FROM sqlite_schema WHERE type='table' AND name='taproot_keys'");
              const int rc=sqlite3_step(tables.value.get());
              if(rc==SQLITE_ROW){has_keys=true;tables.Done();}else IssuanceCheck(db_,rc,SQLITE_DONE); }
            if(has_keys) {
                IssuedStatement candidate(db_,"SELECT 1 FROM taproot_keys WHERE address=? OR output_pubkey=?");
                candidate.Text(1,address);candidate.Blob(2,output.data(),32);
                int rc;while((rc=sqlite3_step(candidate.value.get()))==SQLITE_ROW)imported=true;
                IssuanceCheck(db_,rc,SQLITE_DONE);
            }
            // The predecessor import format is an internal scalar under a
            // different public tweak. Resolve it in this snapshot, before any
            // cached scalar or HD label can bypass its durable owner.
            const auto historical_address=AddressCodec::encodeP2TR(
                Network::MAIN,std::vector<uint8_t>(output.begin(),output.end()));
            IssuedStatement legacy(db_,"SELECT private_key_enc FROM imported_keys WHERE address=?");
            legacy.Text(1,historical_address);
            const int legacy_rc=sqlite3_step(legacy.value.get());
            if(legacy_rc==SQLITE_ROW) {
                if(imported) return std::nullopt; // conflicting modern owner
                struct Secret {std::string value;~Secret(){secureClearString(value);}} stored,plain;
                if(sqlite3_column_type(legacy.value.get(),0)!=SQLITE_TEXT)return std::nullopt;
                const auto* bytes=static_cast<const char*>(sqlite3_column_blob(legacy.value.get(),0));
                const int size=sqlite3_column_bytes(legacy.value.get(),0);
                if(!bytes || (wallet_encrypted_?(size!=60 && size!=92):size!=64))return std::nullopt;
                stored.value.assign(bytes,size);
                legacy.Done();
                { IssuedStatement policy(db_,"SELECT value FROM settings WHERE key='wallet_encrypted'");
                  const int rc=sqlite3_step(policy.value.get());
                  if(rc==SQLITE_ROW){if(!text_matches(policy.value.get(),0,wallet_encrypted_?"1":"0"))return std::nullopt;policy.Done();}
                  else {IssuanceCheck(db_,rc,SQLITE_DONE);if(wallet_encrypted_)return std::nullopt;} }
                { IssuedStatement metadata(db_,"SELECT encrypted FROM encryption_metadata WHERE id=1");
                  const int rc=sqlite3_step(metadata.value.get());
                  if(rc==SQLITE_ROW){if(!int_matches(metadata.value.get(),0,wallet_encrypted_?1:0))return std::nullopt;metadata.Done();}
                  else {IssuanceCheck(db_,rc,SQLITE_DONE);if(wallet_encrypted_)return std::nullopt;} }
                if(wallet_encrypted_ && encryption_key_.size()!=32)return std::nullopt;
                plain.value=wallet_encrypted_?decryptData(stored.value,encryption_key_):stored.value;
                struct Bytes {std::vector<uint8_t> value;~Bytes(){secureClearBytes(value);}} decoded;
                if(wallet_encrypted_ && plain.value.size()==32)
                    decoded.value.assign(plain.value.begin(),plain.value.end());
                else if(plain.value.size()!=64 || !util::unhex(plain.value,decoded.value) || decoded.value.size()!=32)
                    return std::nullopt;
                struct Scalar {std::array<uint8_t,32> value{};~Scalar(){OPENSSL_cleanse(value.data(),value.size());}} scalar;
                std::copy(decoded.value.begin(),decoded.value.end(),scalar.value.begin());
                std::array<uint8_t,32> internal{},derived_output{},tweak{};int parity=0;
                if(!TaprootKeys::DeriveXOnlyPubkey(scalar.value,internal,parity))return std::nullopt;
                std::array<uint8_t,33> tweak_input{};
                std::copy(internal.begin(),internal.end(),tweak_input.begin());
                ::SHA256(tweak_input.data(),tweak_input.size(),tweak.data());
                std::unique_ptr<secp256k1_context,decltype(&secp256k1_context_destroy)> context(
                    secp256k1_context_create(SECP256K1_CONTEXT_VERIFY),secp256k1_context_destroy);
                secp256k1_xonly_pubkey point{},result{};secp256k1_pubkey tweaked{};
                if(!context || !secp256k1_xonly_pubkey_parse(context.get(),&point,internal.data()) ||
                   !secp256k1_xonly_pubkey_tweak_add(context.get(),&tweaked,&point,tweak.data()) ||
                   !secp256k1_xonly_pubkey_from_pubkey(context.get(),&result,nullptr,&tweaked) ||
                   !secp256k1_xonly_pubkey_serialize(context.get(),derived_output.data(),&result) ||
                   derived_output!=output)return std::nullopt;
                if(read)read->Commit();
                if(policy)*policy=SigningKeyPolicy::TaprootHistoricalImport;
                // The compatibility API still returns the INTERNAL scalar.
                // Typed callers receive the separately carried tweak policy.
                return std::vector<uint8_t>(scalar.value.begin(),scalar.value.end());
            }
            IssuanceCheck(db_,legacy_rc,SQLITE_DONE);
            if(imported) {
                // Missing, old incomplete, or conflicting tuples refuse. Lookup
                // never backfills a mapping or treats an import as HD account0.
                if(!has_keys)return std::nullopt;
                const bool wallet_column=IssuanceWalletColumn(db_,"addresses");
                const std::string sql=R"(SELECT k.internal_privkey,k.internal_pubkey,k.output_pubkey,k.is_privkey_encrypted,
                    m.internal_pubkey,m.derivation_path,w.path,w.is_change,a.account,a.change,a.type,a.script_pubkey,)"+
                    std::string(wallet_column?"a.wallet_id":"1")+R"( FROM taproot_keys k
                    JOIN taproot_key_mapping m ON m.output_pubkey=k.output_pubkey
                    JOIN watch_scripts w ON w.script_pubkey=? JOIN addresses a ON a.address=k.address
                    WHERE k.address=?)";
                IssuedStatement tuple(db_,sql.c_str());tuple.Blob(1,imported_script.data(),34);tuple.Text(2,address);
                IssuanceCheck(db_,sqlite3_step(tuple.value.get()),SQLITE_ROW);auto* q=tuple.value.get();
                const auto key_blob=[&](int col,std::array<uint8_t,32>& dest) {
                    if(sqlite3_column_type(q,col)!=SQLITE_BLOB)throw std::runtime_error("Invalid imported public key type");
                    const auto* bytes=static_cast<const uint8_t*>(sqlite3_column_blob(q,col));
                    if(!bytes || sqlite3_column_bytes(q,col)!=32)
                        throw std::runtime_error("Invalid imported public key");
                    std::copy(bytes,bytes+32,dest.begin());
                };
                std::array<uint8_t,32> internal{},stored_output{},mapped{};
                key_blob(1,internal);key_blob(2,stored_output);key_blob(4,mapped);
                const auto path="tr("+util::hex(std::vector<uint8_t>(internal.begin(),internal.end())).substr(0,8)+"...)";
                if(stored_output!=output || mapped!=internal || !text_matches(q,5,path) || !text_matches(q,6,path) ||
                   !int_matches(q,7,0) || !int_matches(q,8,-1) || !int_matches(q,9,0) ||
                   !text_matches(q,10,"p2tr") || !text_matches(q,11,canonical_script) || !int_matches(q,12,1) ||
                   !int_matches(q,3,wallet_encrypted_?1:0))return std::nullopt;
                struct Secret {std::string value;~Secret(){secureClearString(value);}} stored,plain;
                if(sqlite3_column_type(q,0)!=SQLITE_BLOB)return std::nullopt;
                const auto* bytes=static_cast<const char*>(sqlite3_column_blob(q,0));
                const int size=sqlite3_column_bytes(q,0);
                if(!bytes || size!=(wallet_encrypted_?60:32))return std::nullopt;
                stored.value.assign(bytes,size);tuple.Done();
                // Match the durable encryption policy, not merely the blob flag.
                { IssuedStatement policy(db_,"SELECT value FROM settings WHERE key='wallet_encrypted'");
                  const int rc=sqlite3_step(policy.value.get());
                  if(rc==SQLITE_ROW){if(!text_matches(policy.value.get(),0,wallet_encrypted_?"1":"0"))return std::nullopt;policy.Done();}
                  else {IssuanceCheck(db_,rc,SQLITE_DONE);if(wallet_encrypted_)return std::nullopt;} }
                { IssuedStatement metadata(db_,"SELECT encrypted FROM encryption_metadata WHERE id=1");
                  const int rc=sqlite3_step(metadata.value.get());
                  if(rc==SQLITE_ROW){if(!int_matches(metadata.value.get(),0,wallet_encrypted_?1:0))return std::nullopt;metadata.Done();}
                  else {IssuanceCheck(db_,rc,SQLITE_DONE);if(wallet_encrypted_)return std::nullopt;} }
                if(wallet_encrypted_ && encryption_key_.size()!=32)return std::nullopt;
                plain.value=wallet_encrypted_?decryptData(stored.value,encryption_key_):stored.value;
                if(plain.value.size()!=32)return std::nullopt;
                struct Key {std::array<uint8_t,32> value{};~Key(){OPENSSL_cleanse(value.data(),value.size());}} secret;
                std::copy(plain.value.begin(),plain.value.end(),secret.value.begin());
                std::array<uint8_t,32> derived{},tweaked{};int parity=0;
                if(!TaprootKeys::DeriveXOnlyPubkey(secret.value,derived,parity) || derived!=internal ||
                   !TaprootKeys::ComputeTweakedPubkey(derived,tweaked) || tweaked!=output)return std::nullopt;
                if(read)read->Commit();
                // Do not cache imported plaintext: every lookup must recheck the
                // persistent key, public bindings and current encryption owner.
                return std::vector<uint8_t>(secret.value.begin(),secret.value.end());
            }
            if(read)read->Commit();
        } catch(const std::exception&) {
            WLOG_ERR("Imported Taproot signing key lookup refused");
            return std::nullopt;
        }
    }

    // HD lookup authenticates the current durable tuple in one snapshot. A
    // plaintext cache, recognition label or inferred current-network path is
    // never a substitute for a recorded owner. No lookup repairs wallet rows.
    try {
        auto lease=AcquireDatabaseLease();
        if(!db_ || (owned_transaction ? sqlite3_get_autocommit(db_) : !sqlite3_get_autocommit(db_)) || (recovery_seeds_ && !pinned_signing))return std::nullopt;
        if(!pinned_signing)checkUnlockTimeout();
        if(wallet_locked_ || master_seed_.size()!=64)return std::nullopt;
        std::vector<uint8_t> script;
        if(!util::unhex(script_pubkey,script) || script.empty())return std::nullopt;
        std::optional<IssuedAddressTransaction> read;
        if(!owned_transaction)read.emplace(db_);
        std::optional<std::array<uint32_t,5>> path;
        if(!checked)path=AuthenticateHdInventory(db_,master_seed_,&script);
        else if(const auto found=checked->paths.find(script);found!=checked->paths.end())path=found->second;
        if(!path)return std::nullopt;
        BIP32Deriver deriver(master_seed_.data(),master_seed_.size());
        for(size_t i=0;i<3;++i)deriver.deriveHardened((*path)[i]);
        deriver.deriveNormal((*path)[3]);deriver.deriveNormal((*path)[4]);
        struct Scalar {std::array<uint8_t,32> value;~Scalar(){OPENSSL_cleanse(value.data(),value.size());}} scalar{deriver.getPrivateKey()};
        struct Secret {std::vector<uint8_t> value;~Secret(){secureClearBytes(value);}} secret;
        secret.value.assign(scalar.value.begin(),scalar.value.end());
        if(read)read->Commit();
        return std::move(secret.value);
    } catch(const std::exception&) {
        WLOG_ERR("HD signing key lookup refused");return std::nullopt;
    }
}

bool WalletManager::hasSigningMaterialForScriptPubKey(const std::string& script_pubkey) const {
    if (script_pubkey.empty() || !db_ || !hasActiveWallet()) {
        return false;
    }

    if (getDerivationPath(script_pubkey).has_value()) {
        return true;
    }

    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "SELECT 1 FROM addresses WHERE script_pubkey = ? LIMIT 1";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, script_pubkey.c_str(), -1, SQLITE_STATIC);
            const bool found = sqlite3_step(stmt) == SQLITE_ROW;
            sqlite3_finalize(stmt);
            if (found) {
                return true;
            }
        }
    }

    // Phase 10: v7 P2MR (witness v3) ownership is tracked in watch_scripts
    // rather than addresses/address_derivation_paths — it's registered by
    // wallet.getnewp2mraddress and keyed by the 34-byte scriptPubKey blob
    // (0x53 0x20 || merkle_root). Without this branch, P2MR UTXOs would
    // flow through listunspent with solvable=false → spendable=false, and
    // coin selection would never pick them.
    if (script_pubkey.length() == 68 && script_pubkey.rfind("5320", 0) == 0) {
        std::vector<uint8_t> spk_bytes;
        spk_bytes.reserve(34);
        for (size_t i = 0; i + 1 < script_pubkey.length(); i += 2) {
            spk_bytes.push_back(static_cast<uint8_t>(
                std::stoi(script_pubkey.substr(i, 2), nullptr, 16)));
        }
        if (getWatchScriptPath(spk_bytes).has_value()) {
            return true;
        }
    }

    // Imported keys are stored by address, so reconstruct the address for
    // supported script shapes and probe imported_keys directly.
    if (script_pubkey.length() == 68 && script_pubkey.rfind("5120", 0) == 0) {
        try {
            std::vector<uint8_t> pubkey_bytes;
            pubkey_bytes.reserve(32);
            for (size_t i = 4; i < script_pubkey.length(); i += 2) {
                pubkey_bytes.push_back(static_cast<uint8_t>(std::stoi(script_pubkey.substr(i, 2), nullptr, 16)));
            }

            const std::string address = AddressCodec::encodeP2TR(Network::MAIN, pubkey_bytes);
            sqlite3_stmt* stmt = nullptr;
            const char* sql = "SELECT 1 FROM imported_keys WHERE address = ? LIMIT 1";
            if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, address.c_str(), -1, SQLITE_STATIC);
                const bool found = sqlite3_step(stmt) == SQLITE_ROW;
                sqlite3_finalize(stmt);
                if (found) {
                    return true;
                }
            }
        } catch (const std::exception&) {
            return false;
        }
    }

    return false;
}

std::optional<std::string> WalletManager::getDerivationPath(const std::string& script_pubkey) const {
    if (!db_) return std::nullopt;

    sqlite3_stmt* stmt = nullptr;
    // ⚠️ OWNERSHIP LOGIC - Uses scriptPubKey (consensus data), NOT address (display string)
    const char* sql = "SELECT derivation_path FROM address_derivation_paths WHERE script_pubkey = ?";

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        WLOG_ERR("Failed to prepare derivation path query");
        return std::nullopt;
    }

    sqlite3_bind_text(stmt, 1, script_pubkey.c_str(), -1, SQLITE_STATIC);

    std::optional<std::string> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (path) {
            result = std::string(path);
        }
    }

    sqlite3_finalize(stmt);
    return result;
}

std::optional<std::string> WalletManager::getWatchScriptPath(const std::vector<uint8_t>& script_pubkey) const {
    if (!db_ || script_pubkey.empty()) return std::nullopt;
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT path FROM watch_scripts WHERE script_pubkey = ? LIMIT 1";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_blob(stmt, 1, script_pubkey.data(), static_cast<int>(script_pubkey.size()), SQLITE_TRANSIENT);
    std::optional<std::string> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (path && path[0] != '\0') result = std::string(path);
    }
    sqlite3_finalize(stmt);
    return result;
}

std::optional<std::string> WalletManager::getScriptPubKeyForAddress(const std::string& address) const {
    if (!db_) return std::nullopt;

    sqlite3_stmt* stmt = nullptr;
    // ⚠️ TEMPORARY BRIDGE - This function exists only to support migration from address-based to scriptPubKey-based lookups
    const char* sql = "SELECT script_pubkey FROM addresses WHERE address = ?";

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        WLOG_ERR("Failed to prepare scriptPubKey query");
        return std::nullopt;
    }

    sqlite3_bind_text(stmt, 1, address.c_str(), -1, SQLITE_STATIC);

    std::optional<std::string> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* spk = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (spk) {
            result = std::string(spk);
        }
    }

    sqlite3_finalize(stmt);
    return result;
}

std::string WalletManager::getPrivateKeyForPath(const std::string& derivation_path) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    WLOG_INFO("🔑 getPrivateKeyForPath() called with path: " + derivation_path);

    // ═══════════════════════════════════════════════════════════════════════
    // Week 1 Day 5: Refactored to use DerivePrivateKey (descriptor wallet)
    // ═══════════════════════════════════════════════════════════════════════

    // Check if wallet is active and unlocked
    if (!hasActiveWallet()) {
        WLOG_ERR("🔑 ❌ No active wallet");
        return "";
    }

    WLOG_INFO("🔑 Wallet state: locked=" + std::to_string(wallet_locked_) +
              ", encrypted=" + std::to_string(wallet_encrypted_));

    if (wallet_locked_) {
        WLOG_ERR("🔑 ❌ Wallet is LOCKED - cannot access private keys");
        return "";
    }

    // Unencrypted wallets should keep seed in memory, but recover defensively if it was cleared.
    if (master_seed_.empty() && !wallet_locked_) {
        auto seed_opt = loadMasterSeed("");
        if (seed_opt.has_value()) {
            master_seed_ = seed_opt.value();
            WLOG_INFO("🔑 Recovered master seed in-memory for unencrypted wallet path derivation");
        }
    }

    if (derivation_path.empty() || derivation_path.substr(0, 2) != "m/") {
        WLOG_ERR("🔑 ❌ Invalid derivation path: " + derivation_path);
        return "";
    }
    try {
        dinero::wallet::RejectRetiredLegacyCoinTypeText(derivation_path, "wallet private-key derivation");
    } catch (const std::exception& e) {
        WLOG_ERR(std::string("🔑 ❌ ") + e.what());
        return "";
    }

    WLOG_DEBUG("🔑 Deriving private key for path: " + derivation_path);

    // Parse derivation path to KeyOriginInfo
    auto origin_opt = wallet::KeyOriginInfo::parsePathString(derivation_path);
    if (!origin_opt.has_value()) {
        WLOG_ERR("🔑 ❌ Failed to parse derivation path: " + derivation_path);
        return "";
    }

    // Derive private key using descriptor wallet method
    auto privkey_opt = DerivePrivateKey(origin_opt.value());
    if (!privkey_opt.has_value()) {
        WLOG_ERR("🔑 ❌ Failed to derive private key for path: " + derivation_path);
        return "";
    }

    std::vector<uint8_t> final_privkey = privkey_opt.value();

    // CRITICAL BIP341 FIX: For Taproot (BIP86), DO NOT tweak the private key
    // Taproot key-path spending uses the INTERNAL (untweaked) private key for signing
    // The tweaking is applied to the PUBLIC key to create the output key
    // Signature is verified against the tweaked output key, but made with internal privkey
    //
    // Previous implementation (WRONG): Applied TapTweak to private key
    // Current implementation (CORRECT): Return internal private key as-is
    //
    // This fixes the "Could not retrieve private keys for signing" bug in Phase 4C-lite

    uint32_t purpose = origin_opt->getPurpose();
    bool is_taproot = (purpose == 86);

    if (is_taproot) {
        WLOG_INFO("🔑 ✅ Returning INTERNAL (untweaked) private key for Taproot path: " + derivation_path);
        WLOG_INFO("🔑    BIP341: Signature uses internal key, verified against tweaked output key");
    }

    // Extract private key (32 bytes) and convert to hex
    std::string hex_key;
    hex_key.reserve(64);
    static const char* hex_chars = "0123456789abcdef";
    for (uint8_t byte : final_privkey) {
        hex_key += hex_chars[(byte >> 4) & 0xF];
        hex_key += hex_chars[byte & 0xF];
    }

    WLOG_INFO("🔑 ✅ Successfully derived private key for path: " + derivation_path);

    // Securely erase the private key
    OPENSSL_cleanse(final_privkey.data(), final_privkey.size());

    return hex_key;
}

// ============================================================================
// WIF (Wallet Import Format) Implementation
// ============================================================================

std::vector<uint8_t> WalletManager::decodeWIF(const std::string& wif) {
    // Decode Base58Check
    std::vector<uint8_t> decoded;
    if (!dinero::Address::decodeBase58Check(wif, decoded)) {
        WLOG_ERR("Invalid WIF: Base58Check decode failed");
        return {};
    }

    // Validate length: 33 bytes (uncompressed) or 34 bytes (compressed)
    if (decoded.size() != 33 && decoded.size() != 34) {
        WLOG_ERR("Invalid WIF length: " + std::to_string(decoded.size()));
        return {};
    }

    // Check prefix
    uint8_t prefix = decoded[0];
    bool valid_prefix = (prefix == 0x9E) ||  // Dinero mainnet
                        (prefix == 0x80) ||  // Bitcoin mainnet
                        (prefix == 0xEF);    // Testnet
    if (!valid_prefix) {
        WLOG_ERR("Invalid WIF prefix: 0x" + std::to_string(prefix));
        return {};
    }

    // Check compression suffix if present
    if (decoded.size() == 34) {
        if (decoded[33] != 0x01) {
            WLOG_ERR("Invalid compressed WIF suffix");
            return {};
        }
    }

    // Extract 32-byte private key (skip prefix byte)
    std::vector<uint8_t> privkey(decoded.begin() + 1, decoded.begin() + 33);
    return privkey;
}

std::string WalletManager::encodeWIF(const std::vector<uint8_t>& privkey, bool compressed, bool testnet) {
    if (privkey.size() != 32) {
        WLOG_ERR("Invalid private key length for WIF encoding");
        return "";
    }

    // Build payload: prefix + privkey + optional compression byte
    std::vector<uint8_t> payload;
    payload.reserve(compressed ? 34 : 33);

    // Prefix: 0x9E for Dinero mainnet, 0xEF for testnet
    payload.push_back(testnet ? 0xEF : 0x9E);

    // 32-byte private key
    payload.insert(payload.end(), privkey.begin(), privkey.end());

    // Compression suffix
    if (compressed) {
        payload.push_back(0x01);
    }

    // Base58Check encode
    return dinero::Address::encodeBase58Check(payload);
}

bool WalletManager::validateWIF(const std::string& wif, bool& is_compressed, bool& is_testnet) {
    std::vector<uint8_t> decoded;
    if (!dinero::Address::decodeBase58Check(wif, decoded)) {
        return false;
    }

    if (decoded.size() != 33 && decoded.size() != 34) {
        return false;
    }

    uint8_t prefix = decoded[0];
    is_testnet = (prefix == 0xEF);
    is_compressed = (decoded.size() == 34 && decoded[33] == 0x01);

    // Validate prefix
    return (prefix == 0x9E || prefix == 0x80 || prefix == 0xEF);
}

std::string WalletManager::importPrivateKey(const std::vector<uint8_t>& privkey,
    const std::string& label, uint64_t expected_session, const std::string& expected_address) {
    std::lock_guard<std::recursive_mutex> owner(database_lifecycle_mutex_);
    if (privkey.size()!=32 || !hasActiveWallet()) return {};
    struct Secret {
        std::array<uint8_t,32> value{};
        ~Secret(){OPENSSL_cleanse(value.data(),value.size());}
    } key;
    std::copy(privkey.begin(),privkey.end(),key.value.begin());
    std::array<uint8_t,32> internal{},output{};int parity=0;
    if (!TaprootKeys::DeriveXOnlyPubkey(key.value,internal,parity) ||
        !TaprootKeys::ComputeTweakedPubkey(internal,output)) return {};
    const auto& network=Params().name;
    const auto address=TaprootKeys::CreateTaprootAddress(output,
        network=="regtest"?"rdin":network=="testnet"?"tdin":"din");
    if (address.empty() || (!expected_address.empty() && expected_address!=address)) return {};
    // The existing owner checks legacy inventory in the SAME transaction as
    // persistence. A backup's recorded address cannot silently be substituted.
    if (!storeTaprootKey(address,key.value,internal,output,label,expected_session,true)) return {};
    return address;
}

void WalletManager::cachePrivateKey(const std::string& address, const std::vector<uint8_t>& key) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    // Store private key in cache (in memory only while wallet is unlocked)
    private_key_cache_[address] = key;
    WLOG_DEBUG("Cached private key for address: " + address);
}

void WalletManager::clearPrivateKeyCache() {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    // Securely clear all cached private keys
    for (auto& pair : private_key_cache_) {
        secureClearBytes(pair.second);
    }
    private_key_cache_.clear();
    WLOG_INFO("Cleared private key cache from memory");
}

bool WalletManager::storeMasterSeed(const std::vector<uint8_t>& seed,
                                    const std::string& passphrase,
                                    bool reset_address_state) {
    return storeMasterSeedOwned(seed, passphrase, reset_address_state, nullptr);
}

bool WalletManager::storeMasterSeedOwned(const std::vector<uint8_t>& seed,
    const std::string& passphrase, bool reset_address_state, const std::string* initial_owner,
    std::optional<InitialSeedKind> catalog_kind) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (recovery_seeds_) throw std::logic_error("Wallet recovery key is pinned");
    if (!db_ || current_wallet_id_ < 0) {
        WLOG_ERR("No active wallet to store master seed");
        return false;
    }

    if (seed.size() != 64) {
        WLOG_ERR("Invalid seed size: " + std::to_string(seed.size()) + " (expected 64 bytes)");
        return false;
    }

    try {
        auto lease = AcquireDatabaseLease();
        IssuedAddressTransaction transaction(db_);
        if (catalog_kind && !initial_owner) throw std::logic_error("Catalog requires initial owner");
        if (initial_owner) {
            // Only creation supplies this sealed owner. Never replace an
            // established seed, even if its ciphertext cannot be read.
            IssuedStatement empty(db_, "SELECT 1 FROM hd_seeds");
            empty.Done();
            IssuedStatement owner(db_, "INSERT INTO settings(key,value,updated_at) VALUES(?,?,strftime('%s','now'))");
            owner.Text(1, kInitialOwnerSetting); owner.Text(2, *initial_owner); owner.Done(true);
            if (catalog_kind) wallet::OrchardAccountCatalog::InitializeForInitialSeed(
                db_, seed, *catalog_kind == InitialSeedKind::Generated);
        }
        struct SeedBuffer {
            std::vector<uint8_t> value;
            ~SeedBuffer() { secureClearBytes(value); }
        } previous{master_seed_}, staged{seed};

        // Re-importing the active recovery phrase is an idempotent wallet bind,
        // not a wallet replacement. In particular, embedded/mobile clients bind
        // on every process start and may explicitly skip address derivation after
        // the first successful bind. Clearing address state here would therefore
        // erase watch_scripts and make the otherwise valid retry unusable.
        if (previous.value.empty() && !wallet_locked_) {
            auto existing_seed = loadMasterSeed("");
            if (existing_seed.has_value()) {
                previous.value = std::move(existing_seed.value());
            }
        }
        const bool replaces_wallet_identity =
            reset_address_state && !ConstantTimeEqual(seed, previous.value);
        if (!initial_owner) {
            IssuedStatement catalog(db_, "SELECT 1 FROM settings WHERE key='orchard_account_catalog_v1'");
            const int rc = sqlite3_step(catalog.value.get());
            if (rc != SQLITE_DONE) {
                IssuanceCheck(db_,rc,SQLITE_ROW); catalog.Done();
                if (previous.value.size()!=64 || !ConstantTimeEqual(seed,previous.value))
                    throw std::runtime_error("Seed replacement would orphan Orchard catalog");
                (void)wallet::OrchardAccountCatalog::Read(db_,previous.value);
            }
        }
        if(PaymentColumn(db_)) {
            if(!ConstantTimeEqual(seed,previous.value))
                throw std::runtime_error("Seed replacement would orphan retained payments");
            (void)ReadPendingPaymentsOwned(previous.value);
        }

        // ═══════════════════════════════════════════════════════════════════════
        // Optional address-state reset
        // ═══════════════════════════════════════════════════════════════════════
        // Required when replacing the wallet seed (restore/import flows), but
        // is disabled for initial creation. This preserves the existing
        // replacement decision; it does not certify recovery completeness.
        // ═══════════════════════════════════════════════════════════════════════

        if (replaces_wallet_identity) {
            WLOG_INFO("Clearing address tables for new HD seed import...");

            // Preserve the existing replacement policy, but every required
            // deletion now belongs to the same transaction as the new seed.
            for (const char* table : {"addresses", "address_derivation_paths", "hd_address_book",
                                      "utxos", "watch_scripts", "taproot_key_mapping", "transactions"}) {
                const std::string name(table);
                if (name == "hd_address_book" || name == "taproot_key_mapping") {
                    IssuedStatement exists(db_, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
                    exists.Text(1, name);
                    const int rc = sqlite3_step(exists.value.get());
                    if (rc == SQLITE_DONE) continue; // Optional in older schemas.
                    IssuanceCheck(db_, rc, SQLITE_ROW);
                    exists.Done();
                }
                const std::string sql = "DELETE FROM " + name;
                IssuanceCheck(db_, sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
            }

        }

        // === STEP 1: Generate random salt and nonce ===
        constexpr size_t SALT_SIZE = 32;
        constexpr size_t NONCE_SIZE = 12;
        constexpr size_t TAG_SIZE = 16;
        constexpr uint32_t PBKDF2_ITERATIONS = 600000;

        std::vector<uint8_t> salt(SALT_SIZE);
        std::vector<uint8_t> nonce(NONCE_SIZE);

        if (RAND_bytes(salt.data(), SALT_SIZE) != 1) {
            WLOG_ERR("Failed to generate random salt");
            return false;
        }

        if (RAND_bytes(nonce.data(), NONCE_SIZE) != 1) {
            WLOG_ERR("Failed to generate random nonce");
            return false;
        }

        // === STEP 2: Derive encryption key from passphrase using PBKDF2-HMAC-SHA512 ===
        uint8_t derived_key[64]{};  // PBKDF2-SHA512 gives 64 bytes, we use first 32 for AES-256
        uint8_t aes_key[32]{};
        struct KeyCleanup {
            uint8_t* derived;
            uint8_t* aes;
            ~KeyCleanup() { OPENSSL_cleanse(derived, 64); OPENSSL_cleanse(aes, 32); }
        } key_cleanup{derived_key, aes_key};
        dinero::crypto::PBKDF2_HMAC_SHA512(
            reinterpret_cast<const uint8_t*>(passphrase.data()), passphrase.size(),
            salt.data(), salt.size(),
            PBKDF2_ITERATIONS,
            derived_key, sizeof(derived_key)
        );

        // Use first 32 bytes as AES-256 key
        std::memcpy(aes_key, derived_key, 32);

        // === STEP 3: Encrypt seed with AES-256-GCM ===
        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        if (!ctx) {
            OPENSSL_cleanse(derived_key, sizeof(derived_key));
            OPENSSL_cleanse(aes_key, sizeof(aes_key));
            WLOG_ERR("Failed to create cipher context");
            return false;
        }

        std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> cipher(ctx, EVP_CIPHER_CTX_free);
        bool success = false;
        std::vector<uint8_t> ciphertext(seed.size());
        std::vector<uint8_t> tag(TAG_SIZE);

        do {
            // Initialize AES-256-GCM encryption
            if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, aes_key, nonce.data()) != 1) {
                WLOG_ERR("Failed to initialize AES-256-GCM encryption");
                break;
            }

            // Encrypt the seed
            int len = 0;
            if (EVP_EncryptUpdate(ctx, ciphertext.data(), &len, seed.data(), seed.size()) != 1) {
                WLOG_ERR("Failed to encrypt seed");
                break;
            }

            int ciphertext_len = len;

            // Finalize encryption
            if (EVP_EncryptFinal_ex(ctx, ciphertext.data() + len, &len) != 1) {
                WLOG_ERR("Failed to finalize encryption");
                break;
            }

            ciphertext_len += len;

            // Get authentication tag
            if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, TAG_SIZE, tag.data()) != 1) {
                WLOG_ERR("Failed to get GCM tag");
                break;
            }

            // === STEP 4: Store encrypted_seed + salt + nonce + tag in database ===
            // Format: salt(32) + nonce(12) + ciphertext(64) + tag(16) = 124 bytes total
            std::vector<uint8_t> encrypted_blob;
            encrypted_blob.reserve(SALT_SIZE + NONCE_SIZE + ciphertext_len + TAG_SIZE);
            encrypted_blob.insert(encrypted_blob.end(), salt.begin(), salt.end());
            encrypted_blob.insert(encrypted_blob.end(), nonce.begin(), nonce.end());
            encrypted_blob.insert(encrypted_blob.end(), ciphertext.begin(), ciphertext.begin() + ciphertext_len);
            encrypted_blob.insert(encrypted_blob.end(), tag.begin(), tag.end());

            // Insert or replace into hd_seeds table (per-wallet DB uses id=1)
            IssuedStatement row(db_, R"(
                INSERT OR REPLACE INTO hd_seeds (id, encrypted_seed, salt, coin_type, encryption_version, created_at)
                VALUES (1, ?, ?, ?, 2, strftime('%s','now'))
            )");
            row.Blob(1, encrypted_blob.data(), static_cast<int>(encrypted_blob.size()));
            row.Blob(2, salt.data(), static_cast<int>(salt.size()));
            row.Int(3, static_cast<int>(dinero::consensus::DINERO_COIN_TYPE));
            row.Done(true);

            IssuedStatement metadata(db_, R"(
                INSERT OR REPLACE INTO encryption_metadata (
                    id, encrypted, kdf, kdf_iterations, cipher, salt, created_at, updated_at
                )
                VALUES (1, COALESCE((SELECT encrypted FROM encryption_metadata WHERE id = 1), 0),
                        'pbkdf2-hmac-sha512', 600000, 'AES-256-GCM', ?,
                        COALESCE((SELECT created_at FROM encryption_metadata WHERE id = 1), strftime('%s','now')),
                        strftime('%s','now'))
            )");
            metadata.Blob(1, salt.data(), static_cast<int>(salt.size()));
            metadata.Done(true);

            // Any operation that replaces the seed invalidates the old mnemonic
            // binding. Clear it after the seed write succeeds; encryption passes
            // reset_address_state=false because they preserve the same identity.
            if (replaces_wallet_identity) {
                const auto set = [&](const char* name, const char* value) {
                    IssuedStatement setting(db_, "INSERT OR REPLACE INTO settings(key,value,updated_at) VALUES(?,?,strftime('%s','now'))");
                    setting.Text(1, name); setting.Text(2, value); setting.Done(true);
                };
                set(kBip39RecoverySetting, "");
                set(kBip39BackupAcknowledgedSetting, "0");
            }

            // Allocate the live seed before writing and publish only after the
            // required rows and commit succeed. The old live seed is cleansed.
            transaction.Commit();
            master_seed_.swap(staged.value);

            success = true;

        } while (false);

        // Cleanup
        OPENSSL_cleanse(derived_key, sizeof(derived_key));
        OPENSSL_cleanse(aes_key, sizeof(aes_key));

        return success;
    } catch (const std::exception& e) {
        WLOG_ERR(std::string("Failed to persist HD wallet seed: ") + e.what());
        return false;
    }
}

bool WalletManager::storeAuthoritativeBip39Mnemonic(
    const std::string& mnemonic,
    const std::string& bip39_passphrase,
    std::string* error_out) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!db_ || current_wallet_id_ < 0) {
        SetRecoveryError(error_out, "no active wallet");
        return false;
    }
    if (master_seed_.size() != 64) {
        SetRecoveryError(error_out, "active wallet seed is unavailable; unlock the wallet first");
        return false;
    }
    if (!bip39::ValidateMnemonic(mnemonic)) {
        SetRecoveryError(error_out, "mnemonic is not valid BIP39 recovery material");
        return false;
    }

    std::vector<uint8_t> entropy;
    std::vector<uint8_t> derived_seed;
    if (!bip39::MnemonicToEntropy(mnemonic, entropy) || entropy.empty() ||
        !bip39::MnemonicToSeed(mnemonic, bip39_passphrase, derived_seed)) {
        SetRecoveryError(error_out, "failed to derive BIP39 recovery material");
        secureClearBytes(entropy);
        secureClearBytes(derived_seed);
        return false;
    }
    if (!ConstantTimeEqual(derived_seed, master_seed_)) {
        SetRecoveryError(error_out, "mnemonic/passphrase does not reproduce the active wallet seed");
        secureClearBytes(entropy);
        secureClearBytes(derived_seed);
        return false;
    }

    std::array<uint8_t, 32> key{};
    std::vector<uint8_t> plaintext;
    try {
        key = DeriveBip39RecoveryKey(master_seed_);
        std::vector<uint8_t> nonce(kBip39RecoveryNonceSize);
        if (RAND_bytes(nonce.data(), nonce.size()) != 1) {
            OPENSSL_cleanse(key.data(), key.size());
            SetRecoveryError(error_out, "failed to generate recovery-record nonce");
            secureClearBytes(entropy);
            secureClearBytes(derived_seed);
            return false;
        }

        plaintext.reserve(1 + entropy.size());
        plaintext.push_back(bip39_passphrase.empty() ? 0 : kBip39PassphraseRequired);
        plaintext.insert(plaintext.end(), entropy.begin(), entropy.end());
        std::vector<uint8_t> ciphertext = crypto::encryptAesGcm(plaintext, key, nonce);

        std::vector<uint8_t> record;
        record.reserve(1 + nonce.size() + ciphertext.size());
        record.push_back(kBip39RecoveryRecordVersion);
        record.insert(record.end(), nonce.begin(), nonce.end());
        record.insert(record.end(), ciphertext.begin(), ciphertext.end());

        setSetting(kBip39RecoverySetting, util::hex(record));
        setSetting(kBip39BackupAcknowledgedSetting, "0");

        OPENSSL_cleanse(key.data(), key.size());
        secureClearBytes(plaintext);
        secureClearBytes(entropy);
        secureClearBytes(derived_seed);
        return true;
    } catch (const std::exception& e) {
        SetRecoveryError(error_out, std::string("failed to persist recovery record: ") + e.what());
        OPENSSL_cleanse(key.data(), key.size());
        secureClearBytes(plaintext);
        secureClearBytes(entropy);
        secureClearBytes(derived_seed);
        return false;
    }
}

std::optional<Bip39RecoveryMaterial> WalletManager::loadAuthoritativeBip39Mnemonic(
    std::string* error_out, const std::vector<uint8_t>* seed_of_locked_wallet) const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    const auto& seed = seed_of_locked_wallet ? *seed_of_locked_wallet : master_seed_;
    if (!db_ || current_wallet_id_ < 0) {
        SetRecoveryError(error_out, "no active wallet");
        return std::nullopt;
    }

    const std::string encoded = getSetting(kBip39RecoverySetting);
    if (encoded.empty()) {
        SetRecoveryError(error_out,
                         "no authoritative mnemonic exists for this wallet; it predates mnemonic-backed creation or was created from a raw seed");
        return std::nullopt;
    }
    if (seed.size() != 64) {
        SetRecoveryError(error_out, "wallet is locked; unlock it before exporting recovery material");
        return std::nullopt;
    }

    std::vector<unsigned char> record;
    if (!util::unhex(encoded, record) ||
        record.size() < 1 + kBip39RecoveryNonceSize + 16 + 2 ||
        record[0] != kBip39RecoveryRecordVersion) {
        SetRecoveryError(error_out, "authoritative mnemonic record is corrupt or unsupported");
        secureClearBytes(record);
        return std::nullopt;
    }

    std::array<uint8_t, 32> key{};
    std::vector<uint8_t> plaintext;
    try {
        std::vector<uint8_t> nonce(record.begin() + 1,
                                   record.begin() + 1 + kBip39RecoveryNonceSize);
        std::vector<uint8_t> ciphertext(record.begin() + 1 + kBip39RecoveryNonceSize,
                                        record.end());
        key = DeriveBip39RecoveryKey(seed);
        plaintext = crypto::decryptAesGcm(ciphertext, key, nonce);
        OPENSSL_cleanse(key.data(), key.size());
        secureClearBytes(record);

        if (plaintext.size() < 2 || (plaintext[0] & ~kBip39PassphraseRequired) != 0) {
            SetRecoveryError(error_out, "authoritative mnemonic record has invalid flags or entropy");
            secureClearBytes(plaintext);
            return std::nullopt;
        }

        const bool passphrase_required =
            (plaintext[0] & kBip39PassphraseRequired) != 0;
        std::vector<uint8_t> entropy(plaintext.begin() + 1, plaintext.end());
        const std::string mnemonic = bip39::EntropyToMnemonic(entropy.data(), entropy.size());
        secureClearBytes(entropy);
        secureClearBytes(plaintext);
        if (mnemonic.empty() || !bip39::ValidateMnemonic(mnemonic)) {
            SetRecoveryError(error_out, "authoritative mnemonic record does not contain valid BIP39 entropy");
            return std::nullopt;
        }

        // Without a BIP39 passphrase, independently re-derive and compare the
        // seed at every export. With a passphrase, AES-GCM authentication under
        // a key derived from the active seed preserves the creation-time binding;
        // the passphrase itself is deliberately never persisted.
        if (!passphrase_required) {
            std::vector<uint8_t> derived_seed;
            if (!bip39::MnemonicToSeed(mnemonic, "", derived_seed) ||
                !ConstantTimeEqual(derived_seed, seed)) {
                SetRecoveryError(error_out, "authoritative mnemonic no longer matches the active wallet seed");
                secureClearBytes(derived_seed);
                return std::nullopt;
            }
            secureClearBytes(derived_seed);
        }

        Bip39RecoveryMaterial material;
        material.mnemonic = mnemonic;
        material.passphrase_required = passphrase_required;
        material.backup_acknowledged =
            getSetting(kBip39BackupAcknowledgedSetting) == "1";
        return material;
    } catch (const std::exception& e) {
        SetRecoveryError(error_out, std::string("authoritative mnemonic authentication failed: ") + e.what());
        OPENSSL_cleanse(key.data(), key.size());
        secureClearBytes(plaintext);
        secureClearBytes(record);
        return std::nullopt;
    }
}

bool WalletManager::hasAuthoritativeBip39Mnemonic() const {
    return !getSetting(kBip39RecoverySetting).empty();
}

bool WalletManager::acknowledgeBip39Backup(const std::string& mnemonic,
                                           bool passphrase_backed_up,
                                           std::string* error_out) {
    auto material = loadAuthoritativeBip39Mnemonic(error_out);
    if (!material.has_value()) {
        return false;
    }
    if (material->mnemonic.size() != mnemonic.size() ||
        CRYPTO_memcmp(material->mnemonic.data(), mnemonic.data(), mnemonic.size()) != 0) {
        SetRecoveryError(error_out, "mnemonic does not match the active wallet recovery record");
        OPENSSL_cleanse(material->mnemonic.data(), material->mnemonic.size());
        return false;
    }
    if (material->passphrase_required && !passphrase_backed_up) {
        SetRecoveryError(error_out,
                         "this wallet requires its separate BIP39 passphrase; confirm that it is backed up too");
        OPENSSL_cleanse(material->mnemonic.data(), material->mnemonic.size());
        return false;
    }

    try {
        setSetting(kBip39BackupAcknowledgedSetting, "1");
        OPENSSL_cleanse(material->mnemonic.data(), material->mnemonic.size());
        return true;
    } catch (const std::exception& e) {
        SetRecoveryError(error_out, std::string("failed to record backup acknowledgment: ") + e.what());
        OPENSSL_cleanse(material->mnemonic.data(), material->mnemonic.size());
        return false;
    }
}

std::optional<std::vector<uint8_t>> WalletManager::loadMasterSeed(const std::string& passphrase) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!db_ || current_wallet_id_ < 0) {
        WLOG_ERR("No active wallet to load master seed from");
        return std::nullopt;
    }

    // Capture the established envelope in one checked statement before deriving
    // any secret. This read may borrow the caller's transaction, never commit it.
    std::vector<uint8_t> encrypted_blob;
    int64_t encryption_version = 0;
    {
        sqlite3_stmt* raw = nullptr;
        const int prepared = sqlite3_prepare_v2(
            db_, "SELECT encrypted_seed, encryption_version FROM hd_seeds WHERE id = 1",
            -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
        if (prepared != SQLITE_OK || sqlite3_step(stmt.get()) != SQLITE_ROW)
            return std::nullopt;
        const int version_type = sqlite3_column_type(stmt.get(), 1);
        if (sqlite3_column_type(stmt.get(), 0) != SQLITE_BLOB ||
            sqlite3_column_bytes(stmt.get(), 0) != 124 ||
            (version_type != SQLITE_INTEGER && version_type != SQLITE_NULL))
            return std::nullopt;
        encryption_version = version_type == SQLITE_NULL ? 0 : sqlite3_column_int64(stmt.get(), 1);
        // Only the documented absent/zero legacy marker may probe both KDFs.
        if (encryption_version < 0 || encryption_version > 2)
            return std::nullopt;
        const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(stmt.get(), 0));
        if (!bytes) return std::nullopt;
        encrypted_blob.assign(bytes, bytes + 124);
        if (sqlite3_step(stmt.get()) != SQLITE_DONE)
            return std::nullopt;
    }

    // === STEP 2: Extract components from encrypted blob ===
    // Format: salt(32) + nonce(12) + ciphertext(64) + tag(16) = 124 bytes
    constexpr size_t SALT_SIZE = 32;
    constexpr size_t NONCE_SIZE = 12;
    constexpr size_t TAG_SIZE = 16;

    // Version-dispatched iteration count:
    //   Version 2 (current) = 600,000 PBKDF2-HMAC-SHA512 iterations
    //   Version 1 (legacy)  = 100,000 PBKDF2-HMAC-SHA512 iterations
    //   Legacy unmarked envelope (0 or NULL): authenticate with both known KDFs
    std::vector<uint32_t> iteration_candidates;
    if (encryption_version == 2) {
        iteration_candidates = {600000};
    } else if (encryption_version == 1) {
        iteration_candidates = {100000};
    } else {
        // Explicit legacy-unmarked version only; unsupported versions refused above.
        iteration_candidates = {600000, 100000};
        WLOG_INFO("Legacy unmarked seed envelope: trying known iteration counts");
    }

    std::vector<uint8_t> salt(encrypted_blob.begin(), encrypted_blob.begin() + SALT_SIZE);
    std::vector<uint8_t> nonce(encrypted_blob.begin() + SALT_SIZE,
                                encrypted_blob.begin() + SALT_SIZE + NONCE_SIZE);

    size_t ciphertext_len = encrypted_blob.size() - SALT_SIZE - NONCE_SIZE - TAG_SIZE;
    std::vector<uint8_t> ciphertext(encrypted_blob.begin() + SALT_SIZE + NONCE_SIZE,
                                    encrypted_blob.begin() + SALT_SIZE + NONCE_SIZE + ciphertext_len);
    std::vector<uint8_t> tag(encrypted_blob.end() - TAG_SIZE, encrypted_blob.end());

    // === STEP 3: Decrypt with canonical PBKDF2-HMAC-SHA512 ===
    for (uint32_t iterations : iteration_candidates) {
        uint8_t derived_key[64];
        dinero::crypto::PBKDF2_HMAC_SHA512(
            reinterpret_cast<const uint8_t*>(passphrase.data()), passphrase.size(),
            salt.data(), salt.size(),
            iterations,
            derived_key, sizeof(derived_key));

        uint8_t aes_key[32];
        std::memcpy(aes_key, derived_key, 32);

        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        if (!ctx) {
            OPENSSL_cleanse(derived_key, sizeof(derived_key));
            OPENSSL_cleanse(aes_key, sizeof(aes_key));
            continue;
        }

        std::vector<uint8_t> plaintext(ciphertext_len);
        bool decrypted = false;

        do {
            if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, aes_key, nonce.data()) != 1) break;

            int len = 0;
            if (EVP_DecryptUpdate(ctx, plaintext.data(), &len, ciphertext.data(), ciphertext_len) != 1) break;
            int plaintext_len = len;

            if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, TAG_SIZE,
                                    const_cast<uint8_t*>(tag.data())) != 1) break;

            if (EVP_DecryptFinal_ex(ctx, plaintext.data() + len, &len) != 1) break;

            plaintext_len += len;
            plaintext.resize(plaintext_len);

            if (plaintext.size() == 64) {
                decrypted = true;
            }
        } while (false);

        EVP_CIPHER_CTX_free(ctx);
        OPENSSL_cleanse(derived_key, sizeof(derived_key));
        OPENSSL_cleanse(aes_key, sizeof(aes_key));

        if (decrypted) {
            return plaintext;
        }

        OPENSSL_cleanse(plaintext.data(), plaintext.size());
    }

    WLOG_ERR("Seed decryption failed for all iteration candidates");
    return std::nullopt;
}

// ============================================================================
// Phase 3D: WalletNotifier interface implementation
// Event-driven wallet updates from blockchain events
// ============================================================================

void WalletManager::onBlockConnected(const Block& block, uint32_t height) {
    if (!hasActiveWallet()) {
        return; // No wallet loaded, nothing to do
    }

    WLOG_INFO("WalletManager: Processing block at height " + std::to_string(height));

    // Update blockchain height for maturity calculations
    setBlockchainHeight(height);

    // Scan all transactions in the block
    for (size_t tx_idx = 0; tx_idx < block.vtx.size(); ++tx_idx) {
        const auto& tx = block.vtx[tx_idx];
        bool is_coinbase = tx.IsCoinbase();

        // Phase 35.1.1: Get real transaction ID (NOT placeholder)
        // Phase M.4.3-B Step 1: Unwrap TxId for string conversion
        std::string txid = tx.GetTxid().AsUint256().GetHex();
        bool existing_history_confirmed = false;

        if (!is_coinbase && current_wallet_id_ != -1) {
            existing_history_confirmed = confirmTransaction(txid, height);
        }

        // Phase 35.1.1: Track if we found any outputs for this transaction
        bool tx_affects_wallet = false;
        double total_received = 0.0;
        std::string receiving_address;

        // Scan all outputs for addresses belonging to this wallet
        for (size_t vout = 0; vout < tx.vout.size(); ++vout) {
            const auto& output = tx.vout[vout];

            // Convert scriptPubKey to hex string
            std::string script_hex;
            for (uint8_t byte : output.scriptPubKey) {
                char buf[3];
                snprintf(buf, sizeof(buf), "%02x", byte);
                script_hex += buf;
            }

            // Check if the scriptPubKey matches any wallet scripts
            if (isScriptMine(script_hex)) {
                // Extract address from scriptPubKey
                std::string address = extractAddressFromScript(output.scriptPubKey);

                // Add UTXO to wallet database
                // Phase M.6.2: Extract value for database boundary (SQLite uses int64_t)
                bool success = addUTXO(
                    txid,
                    static_cast<int>(vout),
                    output.value.GetInt64(),
                    address,
                    script_hex,
                    static_cast<int>(height),
                    is_coinbase
                );

                if (success) {
                    // Phase M.6.2: Extract value for logging/conversion
                        WLOG_INFO("WalletManager: Added UTXO amount: " +
                                          std::to_string(static_cast<double>(output.value.GetUna()) /
                                                         dinero::ConsensusSubsidy::UNA_PER_DIN) + " DIN");

                    // Skip confidential outputs for transaction history — their
                    // value is hidden behind a Pedersen commitment (GetUna()==0).
                    // The shield/unshield RPCs already record the correct amount
                    // via RecordHistory(), so adding a "receive" row here would
                    // either create a duplicate with amount 0 or (on older
                    // schemas without category in the unique constraint)
                    // overwrite the correct shield entry with amount 0.
                    if (output.is_confidential) {
                        WLOG_INFO("WalletManager: Skipping confidential output for tx history "
                                  "(amount recorded by shield RPC): " + txid);
                        continue;
                    }

                    // Phase 35.1.1: Track for transaction history
                    tx_affects_wallet = true;
                    total_received += static_cast<double>(output.value.GetUna()) /
                                      dinero::ConsensusSubsidy::UNA_PER_DIN;
                    if (receiving_address.empty()) {
                        receiving_address = address;
                    }
                }
            }
        }

        // Phase 35.1.1: Record transaction in history if it affects wallet
        if (tx_affects_wallet) {
            if (existing_history_confirmed && !is_coinbase) {
                WLOG_INFO("WalletManager: confirmed existing send/self-spend history for tx " + txid);
            } else {
                std::string category = is_coinbase ? "generate" : "receive";
                std::string label = is_coinbase ? "Mining reward" : "";

                // Use block timestamp for transaction time
                int64_t tx_time = static_cast<int64_t>(block.header.timestamp);

                WLOG_INFO("Phase 35.1.1: Recording transaction to history: " + txid +
                         " (category=" + category + ", amount=" + std::to_string(total_received) +
                         ", address=" + receiving_address + ")");

                // Add transaction to history
                bool tx_added = addTransaction(txid, receiving_address, total_received, category,
                              is_coinbase, label, tx_time, height);

                if (tx_added) {
                    WLOG_INFO("Phase 35.1.1: Successfully added transaction to history");
                } else {
                    WLOG_ERR("Phase 35.1.1: Failed to add transaction to history");
                }
            }
        }

        // Mark wallet UTXOs spent by confirmed transaction inputs.
        // This keeps confirmed balance and change accounting correct.
        int spent_inputs_marked = 0;
        if (!tx.IsCoinbase() && current_wallet_id_ != -1) {
            for (const auto& input : tx.vin) {
                const std::string prev_txid = input.prevout.txid.AsUint256().GetHex();
                const int prev_vout = static_cast<int>(input.prevout.vout);

                sqlite3_stmt* spend_stmt = nullptr;
                const char* spend_sql =
                    "UPDATE utxos SET is_spent = 1 WHERE txid = ? AND vout = ? AND is_spent = 0";

                if (sqlite3_prepare_v2(db_, spend_sql, -1, &spend_stmt, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(spend_stmt, 1, prev_txid.c_str(), -1, SQLITE_STATIC);
                    sqlite3_bind_int(spend_stmt, 2, prev_vout);

                    if (sqlite3_step(spend_stmt) == SQLITE_DONE) {
                        spent_inputs_marked += sqlite3_changes(db_);
                    }
                    sqlite3_finalize(spend_stmt);
                }
            }
        }

        if (spent_inputs_marked > 0) {
            WLOG_INFO("WalletManager: Marked " + std::to_string(spent_inputs_marked) +
                      " wallet inputs as spent for tx " + txid);
        }
    }

    // sync_meta.last_scanned_height is updated by setBlockchainHeight() above
}

void WalletManager::onBlockDisconnected(const Block& block, uint32_t height) {
    const auto database_lease = AcquireDatabaseLease();
    if (!hasActiveWallet()) return;
    if (height == 0 || height > static_cast<uint32_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("Wallet disconnect height is out of range");

    // Failed BEGIN must leave an existing caller transaction untouched. This
    // transaction covers this ordinary wallet only; the worker's index and
    // shielded store are separate and may already have committed rollback.
    exec(db_, "BEGIN IMMEDIATE");
    try {
        auto checked = [&](int result, int expected, const char* phase) {
            if (result != expected)
                throw std::runtime_error(std::string("Wallet disconnect ") + phase +
                                         " failed: " + sqlite3_errmsg(db_));
        };
        using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
        auto prepare = [&](const char* sql, const char* phase) {
            sqlite3_stmt* raw = nullptr;
            const int result = sqlite3_prepare_v2(db_, sql, -1, &raw, nullptr);
            Statement stmt(raw, sqlite3_finalize);
            checked(result, SQLITE_OK, phase);
            return stmt;
        };
        {
            auto exists=prepare("SELECT 1 FROM sqlite_schema WHERE type='table' AND name='wallet_snapshot_recovered_blocks'","recovery cache read");
            const int present=sqlite3_step(exists.get());
            if(present==SQLITE_ROW){
                auto remove=prepare("DELETE FROM wallet_snapshot_recovered_blocks WHERE height>=?","recovery cache prepare");
                checked(sqlite3_bind_int64(remove.get(),1,height),SQLITE_OK,"recovery cache bind");
                checked(sqlite3_step(remove.get()),SQLITE_DONE,"recovery cache removal");
            }else checked(present,SQLITE_DONE,"recovery cache read");
        }
        {
            auto stmt = prepare("DELETE FROM utxos WHERE height = ?", "delete prepare");
            checked(sqlite3_bind_int(stmt.get(), 1, static_cast<int>(height)), SQLITE_OK, "delete bind");
            checked(sqlite3_step(stmt.get()), SQLITE_DONE, "delete");
        }
        {
            // Keep the historical per-wallet schema compatibility of the old
            // history-removal path, but check every statement and binding.
            const bool scoped = IssuanceWalletColumn(db_, "transactions");
            UnconfirmOutgoingHistoryAtHeight(db_,current_wallet_id_,height,scoped);
            auto stmt = prepare(scoped
                ? "DELETE FROM transactions WHERE wallet_id = ? AND height = ?"
                : "DELETE FROM transactions WHERE height = ?", "history prepare");
            int parameter = 1;
            if (scoped)
                checked(sqlite3_bind_int(stmt.get(), parameter++, current_wallet_id_), SQLITE_OK, "history bind");
            checked(sqlite3_bind_int(stmt.get(), parameter, static_cast<int>(height)), SQLITE_OK, "history bind");
            checked(sqlite3_step(stmt.get()), SQLITE_DONE, "history");
        }
        {
            auto stmt = prepare("UPDATE utxos SET is_spent = 0 WHERE txid = ? AND vout = ? AND is_spent = 1", "restore prepare");
            for (const auto& tx : block.vtx) {
                if (tx.IsCoinbase()) continue;
                for (const auto& input : tx.vin) {
                    const std::string prev_txid = input.prevout.txid.AsUint256().GetHex();
                    checked(sqlite3_reset(stmt.get()), SQLITE_OK, "restore reset");
                    checked(sqlite3_bind_text(stmt.get(), 1, prev_txid.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK, "restore bind");
                    checked(sqlite3_bind_int64(stmt.get(), 2, input.prevout.vout), SQLITE_OK, "restore bind");
                    checked(sqlite3_step(stmt.get()), SQLITE_DONE, "restore");
                }
            }
        }
        checked(sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK, "commit");
    } catch (...) {
        if (!sqlite3_get_autocommit(db_) &&
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db_)) std::terminate();
        throw;
    }
    // This remains a later publication/metadata operation, not a durable source
    // acknowledgment. Never lower the visible height after a failed SQL group.
    setBlockchainHeight(height - 1);
}

void WalletManager::onMempoolTransaction(const Transaction& tx) {
    if (!hasActiveWallet()) {
        return;
    }

    // Track unconfirmed transactions that involve wallet addresses
    // Phase M.4.3-D: Use TxId directly
    TxId txid = tx.GetTxid();

    WLOG_INFO("WalletManager: 📬 Processing mempool transaction: " + txid.AsUint256().GetHex().substr(0, 16) + "...");

    // Check if transaction involves any wallet outputs
    bool involves_wallet = false;
    for (const auto& output : tx.vout) {
        // Convert scriptPubKey to hex for checking
        std::string script_hex;
        for (uint8_t byte : output.scriptPubKey) {
            char buf[3];
            snprintf(buf, sizeof(buf), "%02x", byte);
            script_hex += buf;
        }

        // Check if this output belongs to wallet
        if (isScriptMine(script_hex)) {
            involves_wallet = true;

            // Extract address from scriptPubKey
            std::string address = extractAddressFromScript(output.scriptPubKey);

            // Phase M.6.2: Extract value for logging
            WLOG_INFO("WalletManager: Detected incoming unconfirmed output: " +
                      std::to_string(static_cast<double>(output.value.GetUna()) /
                                     dinero::ConsensusSubsidy::UNA_PER_DIN) + " DIN to " + address);

            // Note: We don't add to UTXO set until confirmed in a block
            // This prevents spending unconfirmed coins and double-spend issues
            // Balance queries can optionally include pending transactions
        }
    }

    // Check if transaction spends any wallet inputs
    for (const auto& input : tx.vin) {
        // Query if the input spends a wallet UTXO
        // Phase M.4.3-B Step 1: Unwrap TxId for legacy code
        uint256 prevout_txid = input.prevout.txid.AsUint256();
        uint32_t prevout_vout = input.prevout.vout;

        // Check if this input spends one of our UTXOs
        // Note: This would require UTXO lookup, which we handle separately
        // For now, wallet will detect spending when transaction confirms
    }

    if (involves_wallet) {
        WLOG_INFO("WalletManager: Transaction involves wallet, will track when confirmed");
    }

    // Future enhancement: Add to pending_transactions table for:
    // - Showing unconfirmed balance in UI
    // - Detecting double-spend attempts
    // - Faster UI updates before confirmation
    // - RBF (Replace-By-Fee) tracking
}

// ═══════════════════════════════════════════════════════════════════════════
// UTXO INDEX INTEGRATION - Load existing addresses into UTXOIndex
// ═══════════════════════════════════════════════════════════════════════════

void WalletManager::LoadAddressesIntoUTXOIndex() {
    auto lease = AcquireDatabaseLease();
    if (!utxo_index_) {
        dinero::g_logger.warning("[WalletManager] UTXOIndex not set - cannot load addresses");
        return; // An absent optional index is not an acknowledgment of recovery.
    }
    if (!db_) throw std::runtime_error("Wallet script inventory database unavailable");
    IssuedAddressTransaction read(db_);
    const auto text = [](sqlite3_stmt* q, int col) {
        if (sqlite3_column_type(q,col)!=SQLITE_TEXT)
            throw std::runtime_error("Invalid wallet script inventory text");
        const auto* value=static_cast<const char*>(sqlite3_column_blob(q,col));
        const int size=sqlite3_column_bytes(q,col);
        if (!value || size<=0 || std::memchr(value,0,size))
            throw std::runtime_error("Empty or malformed wallet script inventory text");
        return std::string(value,size);
    };
    const auto integer = [](sqlite3_stmt* q,int col) {
        if (sqlite3_column_type(q,col)!=SQLITE_INTEGER)
            throw std::runtime_error("Invalid wallet script inventory integer");
        return sqlite3_column_int64(q,col);
    };
    const auto parsed_script = [&](sqlite3_stmt* q,int col) {
        std::vector<uint8_t> script;
        if (!util::unhex(text(q,col),script) || script.empty())
            throw std::runtime_error("Invalid wallet address script");
        return script;
    };
    std::map<std::vector<uint8_t>,std::pair<std::string,sqlite3_int64>> captured;
    const auto add = [&](const std::vector<uint8_t>& script,const std::string& path,sqlite3_int64 change) {
        if (change!=0 && change!=1) throw std::runtime_error("Invalid wallet script change flag");
        const auto [it,inserted]=captured.emplace(script,std::make_pair(path,change));
        if (!inserted && it->second!=std::make_pair(path,change))
            throw std::runtime_error("Conflicting persistent wallet script path");
    };
    {
        IssuedStatement q(db_,"SELECT script_pubkey,path,is_change FROM watch_scripts");
        int rc;
        while ((rc=sqlite3_step(q.value.get()))==SQLITE_ROW) {
            auto* row=q.value.get();
            if (sqlite3_column_type(row,0)!=SQLITE_BLOB || sqlite3_column_bytes(row,0)<=0 || !sqlite3_column_blob(row,0))
                throw std::runtime_error("Invalid watched script");
            const auto* raw=static_cast<const uint8_t*>(sqlite3_column_blob(row,0));
            const std::vector<uint8_t> script(raw,raw+sqlite3_column_bytes(row,0));
            add(script,text(row,1),integer(row,2));
        }
        IssuanceCheck(db_,rc,SQLITE_DONE);
    }
    // The same known-script domain used by ordinary delivery. Empty/missing
    // address scripts and orphan descriptors still need independent discovery.
    // An existing watch row never hides another address's explicit path record.
    const bool wallet_column=IssuanceWalletColumn(db_,"addresses");
    const std::string sql=R"(SELECT a.script_pubkey,a.account,a.change,a.idx,
        p.derivation_path,p.script_pubkey,p.account,p.change,p.address_index,)"+
        std::string(wallet_column?"a.wallet_id":"1")+R"( FROM addresses a
        LEFT JOIN address_derivation_paths p ON p.address=a.address
        WHERE a.script_pubkey IS NOT NULL AND a.script_pubkey<>'')";
    {
        IssuedStatement q(db_,sql.c_str());int rc;
        while ((rc=sqlite3_step(q.value.get()))==SQLITE_ROW) {
            auto* row=q.value.get();const auto script=parsed_script(row,0);
            const auto account=integer(row,1),change=integer(row,2),index=integer(row,3);
            if (integer(row,9)!=1 || account < -1 || index<0 || index>INT_MAX || (change!=0 && change!=1))
                throw std::runtime_error("Invalid wallet address ownership metadata");
            if (sqlite3_column_type(row,4)!=SQLITE_NULL) {
                const auto path=text(row,4);
                if (parsed_script(row,5)!=script || integer(row,6)!=account ||
                    integer(row,7)!=change || integer(row,8)!=index)
                    throw std::runtime_error("Conflicting wallet address path metadata");
                add(script,path,change);
            } else {
                const auto watched=captured.find(script);
                if (watched==captured.end() || watched->second.second!=change)
                    throw std::runtime_error("Wallet address has no consistent recorded script path");
            }
        }
        IssuanceCheck(db_,rc,SQLITE_DONE);
    }
    std::map<std::vector<uint8_t>,std::string> scripts;
    for (const auto& [script,record] : captured) scripts.emplace(script,record.first);
    read.Commit(); // No SQL backfill, invented HD path, or receipt mutation.
    // The wallet/session remains pinned. The index stages a copy under its own
    // script mutex and swaps only after every existing binding agrees.
    utxo_index_->MergeRegisteredAddresses(scripts);
}

void WalletManager::addWatchScript(const std::vector<uint8_t>& script_pubkey, const std::string& path, bool is_change) {
    if (!db_) {
        WLOG_ERR("[addWatchScript] No wallet database open");
        return;
    }
    auto lease = AcquireDatabaseLease();
    if (lease->TypedTransparentState() != LegacyTransparentState::Absent) {
        WLOG_WARN("[addWatchScript] Transparent-only wallet script domain is frozen until Orchard enrollment");
        return;
    }

    // Insert into watch_scripts table (OR IGNORE prevents duplicates)
    const char* sql = "INSERT OR IGNORE INTO watch_scripts (script_pubkey, path, is_change, last_seen_height, created_at) VALUES (?, ?, ?, 0, ?)";
    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        WLOG_ERR("[addWatchScript] Failed to prepare SQL: " + std::string(sqlite3_errmsg(db_)));
        return;
    }

    sqlite3_bind_blob(stmt, 1, script_pubkey.data(), script_pubkey.size(), SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, path.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 3, is_change ? 1 : 0);
    sqlite3_bind_int64(stmt, 4, std::time(nullptr));

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        WLOG_ERR("[addWatchScript] Failed to insert watch script: " + std::string(sqlite3_errmsg(db_)));
        return;
    }

    // Also register with UTXOIndex if available
    if (utxo_index_) {
        utxo_index_->RegisterAddress(script_pubkey, path);
        WLOG_INFO("[addWatchScript] ✅ Registered scriptPubKey with UTXOIndex: " + path);
    }

    WLOG_INFO("[addWatchScript] ✅ Added watch script: " + path);
}

bool WalletManager::storeCovenantDescriptor(
    const CovenantDescriptorRecord& record) {
    if (!db_ ||
        record.descriptor_id.size() != 64 ||
        (record.profile != "ctv" && record.profile != "ccv" &&
         record.profile != "vault") ||
        record.descriptor.empty() ||
        record.script_pubkey.size() != 34 ||
        record.script_pubkey[0] != 0x51 ||
        record.script_pubkey[1] != 0x20) {
        WLOG_ERR("[storeCovenantDescriptor] Invalid record or no active wallet");
        return false;
    }
    auto lease = AcquireDatabaseLease();
    if (lease->TypedTransparentState() != LegacyTransparentState::Absent) {
        WLOG_WARN("[storeCovenantDescriptor] Transparent-only wallet script domain is frozen until Orchard enrollment");
        return false;
    }

    const std::string watch_path =
        std::string(kCovenantWatchPath) + record.descriptor_id;
    sqlite3_stmt* statement = nullptr;
    bool transaction_open = false;
    try {
        exec(db_, "BEGIN IMMEDIATE");
        transaction_open = true;

        const char* insert_sql = R"(
            INSERT OR IGNORE INTO covenant_descriptors
                (descriptor_id, profile, descriptor, script_pubkey, label,
                 parent_descriptor_id)
            VALUES (?, ?, ?, ?, ?, ?)
        )";
        if (sqlite3_prepare_v2(
                db_, insert_sql, -1, &statement, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(
            statement, 1, record.descriptor_id.c_str(), -1,
            SQLITE_TRANSIENT);
        sqlite3_bind_text(
            statement, 2, record.profile.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            statement, 3, record.descriptor.c_str(), -1,
            SQLITE_TRANSIENT);
        sqlite3_bind_blob(
            statement, 4,
            record.script_pubkey.data(),
            static_cast<int>(record.script_pubkey.size()),
            SQLITE_TRANSIENT);
        sqlite3_bind_text(
            statement, 5, record.label.c_str(), -1, SQLITE_TRANSIENT);
        if (record.parent_descriptor_id.empty()) {
            sqlite3_bind_null(statement, 6);
        } else {
            sqlite3_bind_text(
                statement, 6,
                record.parent_descriptor_id.c_str(), -1,
                SQLITE_TRANSIENT);
        }
        if (sqlite3_step(statement) != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
        sqlite3_finalize(statement);
        statement = nullptr;

        // INSERT OR IGNORE is idempotent, but an impossible descriptor-id or
        // script collision must fail closed rather than silently aliasing two
        // recovery records.
        const char* verify_sql = R"(
            SELECT profile, descriptor, script_pubkey
            FROM covenant_descriptors
            WHERE descriptor_id = ?
        )";
        if (sqlite3_prepare_v2(
                db_, verify_sql, -1, &statement, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(
            statement, 1, record.descriptor_id.c_str(), -1,
            SQLITE_TRANSIENT);
        if (sqlite3_step(statement) != SQLITE_ROW) {
            throw std::runtime_error("covenant descriptor insert disappeared");
        }
        const char* stored_profile =
            reinterpret_cast<const char*>(
                sqlite3_column_text(statement, 0));
        const char* stored_descriptor =
            reinterpret_cast<const char*>(
                sqlite3_column_text(statement, 1));
        const auto* stored_script =
            static_cast<const uint8_t*>(
                sqlite3_column_blob(statement, 2));
        const int stored_script_size =
            sqlite3_column_bytes(statement, 2);
        const bool exact_match =
            stored_profile != nullptr &&
            stored_descriptor != nullptr &&
            record.profile == stored_profile &&
            record.descriptor == stored_descriptor &&
            stored_script != nullptr &&
            stored_script_size ==
                static_cast<int>(record.script_pubkey.size()) &&
            std::equal(
                record.script_pubkey.begin(),
                record.script_pubkey.end(),
                stored_script);
        sqlite3_finalize(statement);
        statement = nullptr;
        if (!exact_match) {
            throw std::runtime_error(
                "covenant descriptor identifier or script collision");
        }

        const char* watch_sql = R"(
            INSERT OR IGNORE INTO watch_scripts
                (script_pubkey, path, is_change, last_seen_height, created_at)
            VALUES (?, ?, 0, 0, strftime('%s','now'))
        )";
        if (sqlite3_prepare_v2(
                db_, watch_sql, -1, &statement, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
        sqlite3_bind_blob(
            statement, 1,
            record.script_pubkey.data(),
            static_cast<int>(record.script_pubkey.size()),
            SQLITE_TRANSIENT);
        sqlite3_bind_text(
            statement, 2, watch_path.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(statement) != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
        sqlite3_finalize(statement);
        statement = nullptr;

        // The script is the primary key. INSERT OR IGNORE may therefore have
        // preserved a pre-existing wallet/watch registration with a different
        // ownership path. Committing the descriptor in that case would make
        // SQLite recovery and the in-memory UTXO index disagree about who
        // owns the script.
        const char* verify_watch_sql = R"(
            SELECT path, is_change
            FROM watch_scripts
            WHERE script_pubkey = ?
        )";
        if (sqlite3_prepare_v2(
                db_, verify_watch_sql, -1, &statement, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
        sqlite3_bind_blob(
            statement, 1,
            record.script_pubkey.data(),
            static_cast<int>(record.script_pubkey.size()),
            SQLITE_TRANSIENT);
        if (sqlite3_step(statement) != SQLITE_ROW) {
            throw std::runtime_error("covenant watch-script insert disappeared");
        }
        const char* stored_path =
            reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
        const bool watch_matches =
            stored_path != nullptr &&
            watch_path == stored_path &&
            sqlite3_column_int(statement, 1) == 0;
        sqlite3_finalize(statement);
        statement = nullptr;
        if (!watch_matches) {
            throw std::runtime_error(
                "covenant script collides with an existing watch path");
        }

        exec(db_, "COMMIT");
        transaction_open = false;
    } catch (const std::exception& error) {
        if (statement != nullptr) {
            sqlite3_finalize(statement);
        }
        if (transaction_open) {
            try {
                exec(db_, "ROLLBACK");
            } catch (...) {
            }
        }
        WLOG_ERR(
            "[storeCovenantDescriptor] Failed: " +
            std::string(error.what()));
        return false;
    }

    if (utxo_index_) {
        utxo_index_->RegisterAddress(record.script_pubkey, watch_path);
    }
    WLOG_INFO(
        "[storeCovenantDescriptor] Stored " + record.profile +
        " descriptor " + record.descriptor_id);
    return true;
}

std::optional<CovenantDescriptorRecord>
WalletManager::getCovenantDescriptor(
    const std::string& descriptor_id) const {
    if (!db_ || descriptor_id.empty()) {
        return std::nullopt;
    }
    const char* sql = R"(
        SELECT descriptor_id, profile, descriptor, script_pubkey, label,
               COALESCE(parent_descriptor_id, ''), created_at
        FROM covenant_descriptors
        WHERE descriptor_id = ?
    )";
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(
            db_, sql, -1, &statement, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(
        statement, 1, descriptor_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(statement) != SQLITE_ROW) {
        sqlite3_finalize(statement);
        return std::nullopt;
    }

    CovenantDescriptorRecord result;
    const auto text = [&](int column) -> std::string {
        const char* value =
            reinterpret_cast<const char*>(
                sqlite3_column_text(statement, column));
        return value ? value : "";
    };
    result.descriptor_id = text(0);
    result.profile = text(1);
    result.descriptor = text(2);
    const auto* script =
        static_cast<const uint8_t*>(
            sqlite3_column_blob(statement, 3));
    const int script_size = sqlite3_column_bytes(statement, 3);
    if (script != nullptr && script_size > 0) {
        result.script_pubkey.assign(script, script + script_size);
    }
    result.label = text(4);
    result.parent_descriptor_id = text(5);
    result.created_at = sqlite3_column_int64(statement, 6);
    sqlite3_finalize(statement);
    return result;
}

std::vector<CovenantDescriptorRecord>
WalletManager::listCovenantDescriptors() const {
    std::vector<CovenantDescriptorRecord> result;
    if (!db_) {
        return result;
    }
    const char* sql = R"(
        SELECT descriptor_id
        FROM covenant_descriptors
        ORDER BY created_at, descriptor_id
    )";
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(
            db_, sql, -1, &statement, nullptr) != SQLITE_OK) {
        return result;
    }
    std::vector<std::string> ids;
    while (sqlite3_step(statement) == SQLITE_ROW) {
        const char* id =
            reinterpret_cast<const char*>(
                sqlite3_column_text(statement, 0));
        if (id != nullptr) {
            ids.emplace_back(id);
        }
    }
    sqlite3_finalize(statement);

    result.reserve(ids.size());
    for (const auto& id : ids) {
        auto record = getCovenantDescriptor(id);
        if (record.has_value()) {
            result.push_back(std::move(*record));
        }
    }
    return result;
}

void WalletManager::addAddress(int account, int change, int idx, const std::string& address, const std::string& type) {
    if (!db_) {
        WLOG_ERR("[addAddress] No wallet database open");
        return;
    }
    auto lease = AcquireDatabaseLease();
    if (lease->TypedTransparentState() != LegacyTransparentState::Absent) {
        WLOG_WARN("[addAddress] Transparent-only wallet address domain is frozen until Orchard enrollment");
        return;
    }

    // Insert into addresses table (OR IGNORE prevents duplicates)
    const char* sql = "INSERT OR IGNORE INTO addresses (account, change, idx, address, type, created_at) VALUES (?, ?, ?, ?, ?, ?)";
    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        WLOG_ERR("[addAddress] Failed to prepare SQL: " + std::string(sqlite3_errmsg(db_)));
        return;
    }

    sqlite3_bind_int(stmt, 1, account);
    sqlite3_bind_int(stmt, 2, change);
    sqlite3_bind_int(stmt, 3, idx);
    sqlite3_bind_text(stmt, 4, address.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 5, type.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 6, std::time(nullptr));

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        WLOG_ERR("[addAddress] Failed to insert address: " + std::string(sqlite3_errmsg(db_)));
        return;
    }

    WLOG_INFO("[addAddress] ✅ Added address to wallet: " + address);
}

// ═══════════════════════════════════════════════════════════════
// Taproot Descriptor Import (BIP341 Compliant)
// ═══════════════════════════════════════════════════════════════
// These methods support importing single Taproot keys via tr() descriptor.
// The internal key is stored for signing; the tweaked output key is used
// for address derivation and UTXO matching.
// ═══════════════════════════════════════════════════════════════

void WalletManager::registerTaprootAddress(const std::vector<uint8_t>& script_pubkey,
                                           const std::string& derivation_path,
                                           const std::array<uint8_t, 32>& internal_pubkey,
                                           const std::array<uint8_t, 32>& output_pubkey) {
    if (!db_) {
        WLOG_ERR("[registerTaprootAddress] No wallet database open");
        return;
    }
    auto lease = AcquireDatabaseLease();
    if (lease->TypedTransparentState() != LegacyTransparentState::Absent) {
        WLOG_WARN("[registerTaprootAddress] Transparent-only wallet script domain is frozen until Orchard enrollment");
        return;
    }

    // Register with UTXOIndex for UTXO scanning
    if (utxo_index_) {
        utxo_index_->RegisterAddress(script_pubkey, derivation_path);
        WLOG_INFO("[registerTaprootAddress] ✅ Registered scriptPubKey with UTXOIndex");
    } else {
        WLOG_ERR("[registerTaprootAddress] UTXOIndex not available - address will not be scanned!");
    }

    // Also add to watch_scripts table for persistence
    const char* sql = "INSERT OR IGNORE INTO watch_scripts (script_pubkey, path, is_change, last_seen_height, created_at) VALUES (?, ?, ?, ?, ?)";
    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, script_pubkey.data(), script_pubkey.size(), SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, derivation_path.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, 0);  // not change
        sqlite3_bind_int(stmt, 4, 0);  // last_seen_height
        sqlite3_bind_int64(stmt, 5, std::time(nullptr));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        WLOG_INFO("[registerTaprootAddress] ✅ Persisted to watch_scripts table");
    }

    // Store internal/output pubkey mapping for future reference
    const char* mapping_sql = "INSERT OR REPLACE INTO taproot_key_mapping (output_pubkey, internal_pubkey, derivation_path, created_at) VALUES (?, ?, ?, ?)";
    if (sqlite3_prepare_v2(db_, mapping_sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, output_pubkey.data(), 32, SQLITE_STATIC);
        sqlite3_bind_blob(stmt, 2, internal_pubkey.data(), 32, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, derivation_path.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 4, std::time(nullptr));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        WLOG_INFO("[registerTaprootAddress] ✅ Stored internal/output pubkey mapping");
    }
}

void WalletManager::registerP2MRAddress(const std::vector<uint8_t>& script_pubkey,
                                        const std::string& derivation_path) {
    if (!db_) return;
    auto lease = AcquireDatabaseLease();
    if (lease->TypedTransparentState() != LegacyTransparentState::Absent) {
        WLOG_WARN("[registerP2MRAddress] Transparent-only wallet script domain is frozen until Orchard enrollment");
        return;
    }
    if (!db_) {
        WLOG_ERR("[registerP2MRAddress] No wallet database open");
        return;
    }

    // Live registration: UTXOIndex scans incoming tx outputs against
    // watched_scripts_ via IsOurScript. Without this the P2MR output
    // this address receives funds at won't get indexed as wallet-owned.
    if (utxo_index_) {
        utxo_index_->RegisterAddress(script_pubkey, derivation_path);
        WLOG_INFO("[registerP2MRAddress] ✅ Registered P2MR scriptPubKey with UTXOIndex (path=" +
                  derivation_path + ")");
    } else {
        WLOG_ERR("[registerP2MRAddress] UTXOIndex not available - address will not be scanned");
    }

    // Persistence: watch_scripts is replayed on wallet unlock by
    // LoadAddressesIntoUTXOIndex. Taproot uses the same table; P2MR
    // scriptPubKeys (34 bytes, leading 0x53 0x20) sit alongside
    // Taproot (leading 0x51 0x20) with no schema change required.
    const char* sql = "INSERT OR IGNORE INTO watch_scripts "
                      "(script_pubkey, path, is_change, last_seen_height, created_at) "
                      "VALUES (?, ?, ?, ?, ?)";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, script_pubkey.data(),
                          static_cast<int>(script_pubkey.size()), SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, derivation_path.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, 0);
        sqlite3_bind_int(stmt, 4, 0);
        sqlite3_bind_int64(stmt, 5, std::time(nullptr));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        WLOG_INFO("[registerP2MRAddress] ✅ Persisted to watch_scripts");
    } else {
        WLOG_ERR("[registerP2MRAddress] watch_scripts insert failed to prepare: " +
                 std::string(sqlite3_errmsg(db_)));
    }
}

bool WalletManager::storeTaprootKey(const std::string& address,
                                    const std::array<uint8_t, 32>& internal_privkey,
                                    const std::array<uint8_t, 32>& internal_pubkey,
                                    const std::array<uint8_t, 32>& output_pubkey,
                                    const std::string& label, uint64_t expected_session, bool require_empty_legacy_imports) {
    try {
        auto lease = AcquireDatabaseLease();
        if (!db_ || !sqlite3_get_autocommit(db_) || recovery_seeds_ ||
            (expected_session && lease->Session()!=expected_session)) return false;
        if (lease->TypedTransparentState() != LegacyTransparentState::Absent) return false;
        checkUnlockTimeout();
        IssuedAddressTransaction transaction(db_);
        if (require_empty_legacy_imports) {
            IssuedStatement legacy(db_, "SELECT 1 FROM imported_keys LIMIT 1");
            const int result=sqlite3_step(legacy.value.get());
            if (result==SQLITE_ROW) return false;
            IssuanceCheck(db_,result,SQLITE_DONE);
        }
        const auto text_matches=[](sqlite3_stmt* q,int column,std::string_view expected) {
            const auto* value=sqlite3_column_text(q,column);
            return sqlite3_column_type(q,column)==SQLITE_TEXT && value &&
                sqlite3_column_bytes(q,column)==int(expected.size()) &&
                std::memcmp(value,expected.data(),expected.size())==0;
        };
        // Read the durable policy while the real wallet session is pinned.
        IssuedStatement policy(db_, "SELECT value FROM settings WHERE key='wallet_encrypted'");
        int rc = sqlite3_step(policy.value.get());
        bool encrypted = false;
        const bool policy_present=rc==SQLITE_ROW;
        if (rc == SQLITE_ROW) {
            if (!text_matches(policy.value.get(),0,"0") && !text_matches(policy.value.get(),0,"1")) return false;
            encrypted = text_matches(policy.value.get(),0,"1");
            policy.Done();
        } else IssuanceCheck(db_,rc,SQLITE_DONE);
        { IssuedStatement metadata(db_,"SELECT encrypted FROM encryption_metadata WHERE id=1");
          rc=sqlite3_step(metadata.value.get());
          if(rc==SQLITE_ROW) {
              const int flag=sqlite3_column_int(metadata.value.get(),0);
              if(sqlite3_column_type(metadata.value.get(),0)!=SQLITE_INTEGER || (flag!=0 && flag!=1) ||
                 (policy_present && encrypted!=(flag==1)))return false;
              encrypted=flag==1;metadata.Done();
          } else IssuanceCheck(db_,rc,SQLITE_DONE); }
        if (encrypted != wallet_encrypted_ || (encrypted && (wallet_locked_ || encryption_key_.size()!=32))) return false;

        std::array<uint8_t,32> derived_internal{}, derived_output{}; int parity=0;
        if (!TaprootKeys::DeriveXOnlyPubkey(internal_privkey,derived_internal,parity) ||
            derived_internal!=internal_pubkey ||
            !TaprootKeys::ComputeTweakedPubkey(internal_pubkey,derived_output) || derived_output!=output_pubkey) return false;
        const auto& network=Params().name;
        const std::string hrp=network=="regtest"?"rdin":network=="testnet"?"tdin":"din";
        if (TaprootKeys::CreateTaprootAddress(output_pubkey,hrp)!=address) return false;
        std::vector<uint8_t> script{0x51,0x20};script.insert(script.end(),output_pubkey.begin(),output_pubkey.end());
        const std::string path="tr("+util::hex(std::vector<uint8_t>(internal_pubkey.begin(),internal_pubkey.end())).substr(0,8)+"...)";
        const std::string script_hex=util::hex(script);
        const auto now=std::time(nullptr);
        exec(db_, R"(CREATE TABLE IF NOT EXISTS taproot_keys (
            id INTEGER PRIMARY KEY AUTOINCREMENT, address TEXT UNIQUE NOT NULL,
            internal_privkey BLOB NOT NULL, internal_pubkey BLOB NOT NULL, output_pubkey BLOB NOT NULL,
            label TEXT, created_at INTEGER NOT NULL, is_privkey_encrypted INTEGER NOT NULL DEFAULT 0))");
        bool has_encryption_flag=false;
        { IssuedStatement columns(db_,"PRAGMA table_info(taproot_keys)");
          while ((rc=sqlite3_step(columns.value.get()))==SQLITE_ROW) {
              const auto* name=sqlite3_column_text(columns.value.get(),1);
              if(!name) throw std::runtime_error("Imported key schema unavailable");
              has_encryption_flag |= std::string_view(reinterpret_cast<const char*>(name))=="is_privkey_encrypted";
          }
          IssuanceCheck(db_,rc,SQLITE_DONE); }
        if(!has_encryption_flag)exec(db_,"ALTER TABLE taproot_keys ADD COLUMN is_privkey_encrypted INTEGER NOT NULL DEFAULT 0");
        exec(db_, R"(CREATE TABLE IF NOT EXISTS taproot_key_mapping (
            output_pubkey BLOB PRIMARY KEY, internal_pubkey BLOB NOT NULL,
            derivation_path TEXT, created_at INTEGER NOT NULL))");
        { IssuedStatement watch(db_,"INSERT OR IGNORE INTO watch_scripts(script_pubkey,path,is_change,last_seen_height,created_at) VALUES(?,?,0,0,?)");
          watch.Blob(1,script.data(),int(script.size()));watch.Text(2,path);watch.Int(3,now);watch.Done();
          IssuedStatement verify(db_,"SELECT path,is_change FROM watch_scripts WHERE script_pubkey=?");
          verify.Blob(1,script.data(),int(script.size()));IssuanceCheck(db_,sqlite3_step(verify.value.get()),SQLITE_ROW);
          if(!text_matches(verify.value.get(),0,path) || sqlite3_column_type(verify.value.get(),1)!=SQLITE_INTEGER || sqlite3_column_int(verify.value.get(),1)!=0)
              throw std::runtime_error("Imported key watch path conflict");
          verify.Done(); }
        { IssuedStatement mapping(db_,"INSERT OR IGNORE INTO taproot_key_mapping(output_pubkey,internal_pubkey,derivation_path,created_at) VALUES(?,?,?,?)");
          mapping.Blob(1,output_pubkey.data(),32);mapping.Blob(2,internal_pubkey.data(),32);mapping.Text(3,path);mapping.Int(4,now);mapping.Done();
          IssuedStatement verify(db_,"SELECT internal_pubkey,derivation_path FROM taproot_key_mapping WHERE output_pubkey=?");
          verify.Blob(1,output_pubkey.data(),32);IssuanceCheck(db_,sqlite3_step(verify.value.get()),SQLITE_ROW);
          const auto* key=static_cast<const uint8_t*>(sqlite3_column_blob(verify.value.get(),0));
          if(!key || sqlite3_column_type(verify.value.get(),0)!=SQLITE_BLOB || sqlite3_column_bytes(verify.value.get(),0)!=32 ||
              !std::equal(internal_pubkey.begin(),internal_pubkey.end(),key) || !text_matches(verify.value.get(),1,path))throw std::runtime_error("Imported key mapping conflict");
          verify.Done(); }
        // Cleansed on every exit, including encryption and SQLite failures.
        struct Secret { std::string value; ~Secret(){secureClearString(value);} } raw, stored;
        raw.value.assign(internal_privkey.begin(),internal_privkey.end());
        stored.value=encrypted?encryptData(raw.value,encryption_key_):raw.value;
        { IssuedStatement key(db_, R"(INSERT INTO taproot_keys(address,internal_privkey,internal_pubkey,output_pubkey,label,created_at,is_privkey_encrypted)
            VALUES(?,?,?,?,?,?,?) ON CONFLICT(address) DO UPDATE SET internal_privkey=excluded.internal_privkey,
            label=excluded.label,is_privkey_encrypted=excluded.is_privkey_encrypted
            WHERE internal_pubkey=excluded.internal_pubkey AND output_pubkey=excluded.output_pubkey)");
          key.Text(1,address);key.Blob(2,stored.value.data(),int(stored.value.size()));key.Blob(3,internal_pubkey.data(),32);
          key.Blob(4,output_pubkey.data(),32);key.Text(5,label);key.Int(6,now);key.Int(7,encrypted?1:0);key.Done(true); }
        bool exists=false;const bool wallet_column=IssuanceWalletColumn(db_,"addresses");
        { IssuedStatement existing(db_,wallet_column?
              "SELECT account,type,script_pubkey,wallet_id FROM addresses WHERE address=?":
              "SELECT account,type,script_pubkey,1 FROM addresses WHERE address=?");
          existing.Text(1,address);rc=sqlite3_step(existing.value.get());
          if(rc==SQLITE_ROW) {
              if(sqlite3_column_type(existing.value.get(),0)!=SQLITE_INTEGER || sqlite3_column_int(existing.value.get(),0)!=-1 ||
                 sqlite3_column_type(existing.value.get(),3)!=SQLITE_INTEGER || sqlite3_column_int(existing.value.get(),3)!=1 ||
                 (!text_matches(existing.value.get(),1,"p2tr") && !text_matches(existing.value.get(),1,"taproot_imported")) ||
                 (sqlite3_column_type(existing.value.get(),2)!=SQLITE_NULL && !text_matches(existing.value.get(),2,"") &&
                  !text_matches(existing.value.get(),2,script_hex)))throw std::runtime_error("Imported address ownership conflict");
              exists=true;existing.Done();
          } else IssuanceCheck(db_,rc,SQLITE_DONE); }
        if(!exists) {
            const int next=getNextAddressIndex(-1,0);
            IssuedStatement row(db_,wallet_column?
                "INSERT INTO addresses(wallet_id,account,change,idx,address,type,script_pubkey,label,created_at) VALUES(1,-1,0,?,?,'p2tr',?,?,?)":
                "INSERT INTO addresses(account,change,idx,address,type,script_pubkey,label,created_at) VALUES(-1,0,?,?,'p2tr',?,?,?)");
            row.Int(1,next);row.Text(2,address);row.Text(3,script_hex);row.Text(4,label);row.Int(5,now);row.Done(true);
        } else {
            IssuedStatement row(db_,"UPDATE addresses SET type='p2tr',script_pubkey=?,label=?,is_system_label=0 WHERE address=?");
            row.Text(1,script_hex);row.Text(2,label);row.Text(3,address);row.Done(true);
        }
        transaction.Commit();
        if(utxo_index_)utxo_index_->RegisterAddress(script,path);
        return true;
    } catch(const std::exception& error) {
        WLOG_ERR("[storeTaprootKey] Import refused: "+std::string(error.what()));
        return false;
    }
}

// ═══════════════════════════════════════════════════════════════
// Phase: Wallet Security - Encryption metadata storage
// ═══════════════════════════════════════════════════════════════

bool WalletManager::storeEncryptedWallet(
    const std::string& wallet_name,
    const std::vector<uint8_t>& encrypted_seed_with_tag,
    const std::vector<uint8_t>& salt,
    const std::vector<uint8_t>& nonce,
    int argon2_iterations,
    int argon2_memory_kb,
    int argon2_parallelism,
    uint32_t master_fingerprint
) {
    try {
        // Per-wallet DB: No wallet_id needed (always id=1)
        if (!db_) {
            WLOG_ERR("No wallet database open");
            return false;
        }

        // Validate inputs
        if (encrypted_seed_with_tag.empty()) {
            WLOG_ERR("Encrypted seed is empty");
            return false;
        }
        if (salt.size() != 16) {
            WLOG_ERR("Invalid salt size (expected 16 bytes, got " + std::to_string(salt.size()) + ")");
            return false;
        }
        if (nonce.size() != 12) {
            WLOG_ERR("Invalid nonce size (expected 12 bytes, got " + std::to_string(nonce.size()) + ")");
            return false;
        }

        // Convert master_fingerprint to 4-byte BLOB
        std::vector<uint8_t> fingerprint_blob(4);
        fingerprint_blob[0] = (master_fingerprint >> 24) & 0xFF;
        fingerprint_blob[1] = (master_fingerprint >> 16) & 0xFF;
        fingerprint_blob[2] = (master_fingerprint >> 8) & 0xFF;
        fingerprint_blob[3] = master_fingerprint & 0xFF;

        // Store encrypted seed in hd_seeds table (id=1 for per-wallet DB)
        sqlite3_stmt* stmt = nullptr;
        const char* sql_seed = R"(
            INSERT OR REPLACE INTO hd_seeds (id, encrypted_seed, salt, coin_type, encryption_version, created_at)
            VALUES (1, ?, ?, ?, 2, strftime('%s','now'))
        )";

        if (sqlite3_prepare_v2(db_, sql_seed, -1, &stmt, nullptr) != SQLITE_OK) {
            WLOG_ERR("Failed to prepare statement for storing encrypted seed");
            return false;
        }

        sqlite3_bind_blob(stmt, 1, encrypted_seed_with_tag.data(), encrypted_seed_with_tag.size(), SQLITE_TRANSIENT);
        sqlite3_bind_blob(stmt, 2, salt.data(), salt.size(), SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 3, static_cast<int>(dinero::consensus::DINERO_COIN_TYPE));

        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        if (rc != SQLITE_DONE) {
            WLOG_ERR("Failed to store encrypted seed: " + std::string(sqlite3_errmsg(db_)));
            return false;
        }

        // Store encryption metadata (id=1 for per-wallet DB)
        const char* sql_meta = R"(
            INSERT OR REPLACE INTO encryption_metadata (
                id, encrypted, kdf, kdf_iterations, kdf_memory_kb, kdf_parallelism,
                cipher, salt, nonce, created_at, updated_at
            )
            VALUES (1, 1, 'argon2id', ?, ?, ?, 'AES-256-GCM', ?, ?, strftime('%s','now'), strftime('%s','now'))
        )";

        if (sqlite3_prepare_v2(db_, sql_meta, -1, &stmt, nullptr) != SQLITE_OK) {
            WLOG_ERR("Failed to prepare statement for storing encryption metadata");
            return false;
        }

        sqlite3_bind_int(stmt, 1, argon2_iterations);
        sqlite3_bind_int(stmt, 2, argon2_memory_kb);
        sqlite3_bind_int(stmt, 3, argon2_parallelism);
        sqlite3_bind_blob(stmt, 4, salt.data(), salt.size(), SQLITE_TRANSIENT);
        sqlite3_bind_blob(stmt, 5, nonce.data(), nonce.size(), SQLITE_TRANSIENT);

        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        if (rc != SQLITE_DONE) {
            WLOG_ERR("Failed to store encryption metadata: " + std::string(sqlite3_errmsg(db_)));
            return false;
        }

        // Update wallet_meta with encryption flag and fingerprint
        const char* sql_wallet_meta = "UPDATE wallet_meta SET encrypted = 1, fingerprint = ? WHERE id = 1";
        if (sqlite3_prepare_v2(db_, sql_wallet_meta, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_blob(stmt, 1, fingerprint_blob.data(), fingerprint_blob.size(), SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }

        // Update registry with encryption flag and fingerprint
        if (registry_db_) {
            std::filesystem::path walletPath = dataDir_ / "wallets" / dinero::wallet::Utf8Path("wallet_" + wallet_name + ".db");
            registerWalletInRegistry(wallet_name, dinero::wallet::Utf8String(walletPath), "mainnet", true, fingerprint_blob);
        }

        WLOG_INFO("✅ Stored encrypted wallet metadata for: " + wallet_name);
        return true;

    } catch (const std::exception& e) {
        WLOG_ERR("Exception while storing encrypted wallet: " + std::string(e.what()));
        return false;
    }
}

bool WalletManager::storeUnencryptedWallet(
    const std::string& wallet_name,
    const std::vector<uint8_t>& seed,
    uint32_t master_fingerprint,
    bool seed_already_stored
) {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    try {
        // Per-wallet DB: No wallet_id needed (always id=1)
        if (!db_) {
            WLOG_ERR("No wallet database open");
            return false;
        }

        // Validate inputs
        if (seed.empty()) {
            WLOG_ERR("Seed is empty");
            return false;
        }

        // Convert master_fingerprint to 4-byte BLOB
        std::vector<uint8_t> fingerprint_blob(4);
        fingerprint_blob[0] = (master_fingerprint >> 24) & 0xFF;
        fingerprint_blob[1] = (master_fingerprint >> 16) & 0xFF;
        fingerprint_blob[2] = (master_fingerprint >> 8) & 0xFF;
        fingerprint_blob[3] = master_fingerprint & 0xFF;

        if (seed_already_stored) {
            // createFromBip39() persisted this exact seed and its recovery
            // binding before registry publication. Do not rewrite it here:
            // storeMasterSeed(reset=true) would briefly clear that binding.
            if (!ConstantTimeEqual(seed, master_seed_)) {
                WLOG_ERR("Pre-stored seed does not match active wallet identity");
                return false;
            }
        } else {
            // Existing-wallet replacement/restoration still needs to persist
            // the supplied seed and reset its derivation state.
            if (!storeMasterSeed(seed, "")) {
                WLOG_ERR("Failed to store unencrypted seed");
                return false;
            }
        }

        // Store encryption metadata (mark as unencrypted, id=1 for per-wallet DB)
        sqlite3_stmt* stmt = nullptr;
        const char* sql_meta = R"(
            INSERT OR REPLACE INTO encryption_metadata (
                id, encrypted, kdf, cipher, created_at, updated_at
            )
            VALUES (1, 0, 'none', 'none', strftime('%s','now'), strftime('%s','now'))
        )";

        if (sqlite3_prepare_v2(db_, sql_meta, -1, &stmt, nullptr) != SQLITE_OK) {
            WLOG_ERR("Failed to prepare statement for storing unencrypted metadata");
            return false;
        }

        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        if (rc != SQLITE_DONE) {
            WLOG_ERR("Failed to store unencrypted metadata: " + std::string(sqlite3_errmsg(db_)));
            return false;
        }

        // Update wallet_meta with fingerprint
        const char* sql_wallet_meta = "UPDATE wallet_meta SET encrypted = 0, fingerprint = ? WHERE id = 1";
        if (sqlite3_prepare_v2(db_, sql_wallet_meta, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_blob(stmt, 1, fingerprint_blob.data(), fingerprint_blob.size(), SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }

        // Update registry with fingerprint
        if (registry_db_) {
            std::filesystem::path walletPath = dataDir_ / "wallets" / dinero::wallet::Utf8Path("wallet_" + wallet_name + ".db");
            registerWalletInRegistry(wallet_name, dinero::wallet::Utf8String(walletPath), "mainnet", false, fingerprint_blob);
        }

        WLOG_INFO("✅ Stored unencrypted wallet metadata for: " + wallet_name);
        return true;

    } catch (const std::exception& e) {
        WLOG_ERR("Exception while storing unencrypted wallet: " + std::string(e.what()));
        return false;
    }
}

// ═══════════════════════════════════════════════════════════════════════
// Week 1 Day 5: WalletKeyStore Interface Implementation
// Enables IsMine script ownership queries for descriptor wallet
// ═══════════════════════════════════════════════════════════════════════

bool WalletManager::HaveKey(const wallet::KeyID& key_id) const {
    if (!db_) {
        return false;
    }

    const char* sql = "SELECT COUNT(*) FROM addresses WHERE key_id = ?";
    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, key_id.data(), key_id.size(), SQLITE_STATIC);

        if (sqlite3_step(stmt) == SQLITE_ROW) {
            int count = sqlite3_column_int(stmt, 0);
            sqlite3_finalize(stmt);
            return count > 0;
        }
        sqlite3_finalize(stmt);
    }

    return false;
}

std::optional<wallet::WalletKey> WalletManager::GetKey(const wallet::KeyID& key_id) const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!db_) {
        return std::nullopt;
    }

    const char* sql = "SELECT key_id, internal_key_id, output_key_id, address, script_pubkey FROM addresses WHERE key_id = ? LIMIT 1";
    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, key_id.data(), key_id.size(), SQLITE_STATIC);

        if (sqlite3_step(stmt) == SQLITE_ROW) {
            wallet::WalletKey key;
            key.id = key_id;
            key.spendable = !master_seed_.empty();  // Spendable if we have master seed

            // Get scriptPubKey for derivation path lookup (Bitcoin Core semantics)
            // ⚠️ OWNERSHIP LOGIC - Uses scriptPubKey (consensus data), NOT address
            const unsigned char* spk_ptr = sqlite3_column_text(stmt, 4);
            if (spk_ptr) {
                std::string script_pubkey(reinterpret_cast<const char*>(spk_ptr));

                // Get derivation path by scriptPubKey
                auto path_opt = getDerivationPath(script_pubkey);
                if (path_opt.has_value()) {
                    // Parse KeyOriginInfo from path string like "m/86'/1448'/0'/0/12"
                    auto origin_opt = wallet::KeyOriginInfo::parsePathString(path_opt.value());
                    if (origin_opt.has_value()) {
                        key.origin = origin_opt.value();
                        // BIP32 fingerprint: first 4 bytes of HASH160(master_pubkey)
                        if (!master_seed_.empty()) {
                            try {
                                auto master = dinero::crypto::HDKeychain::fromSeed(master_seed_);
                                auto h160 = master.getHash160();
                                key.origin.fingerprint =
                                    (static_cast<uint32_t>(h160[0]) << 24) |
                                    (static_cast<uint32_t>(h160[1]) << 16) |
                                    (static_cast<uint32_t>(h160[2]) << 8)  |
                                     static_cast<uint32_t>(h160[3]);
                            } catch (...) {
                                key.origin.fingerprint = 0;
                            }
                        } else {
                            key.origin.fingerprint = 0;
                        }
                    }
                }
            }

            // Get internal_key_id if present (Taproot)
            if (sqlite3_column_type(stmt, 1) == SQLITE_BLOB) {
                const void* blob = sqlite3_column_blob(stmt, 1);
                int blob_size = sqlite3_column_bytes(stmt, 1);
                if (blob_size == 20) {
                    wallet::KeyID internal_kid;
                    std::memcpy(internal_kid.data(), blob, 20);
                    key.internal_key_id = internal_kid;
                }
            }

            // Get output_key_id if present (Taproot)
            if (sqlite3_column_type(stmt, 2) == SQLITE_BLOB) {
                const void* blob = sqlite3_column_blob(stmt, 2);
                int blob_size = sqlite3_column_bytes(stmt, 2);
                if (blob_size == 20) {
                    wallet::KeyID output_kid;
                    std::memcpy(output_kid.data(), blob, 20);
                    key.output_key_id = output_kid;
                }
            }

            sqlite3_finalize(stmt);
            return key;
        }
        sqlite3_finalize(stmt);
    }

    return std::nullopt;
}

std::optional<wallet::WalletKey> WalletManager::GetKeyByOutputKeyID(const wallet::KeyID& output_key_id) const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (!db_) {
        return std::nullopt;
    }

    // CRITICAL: For Taproot, look up by output_key_id column, not key_id
    const char* sql = "SELECT key_id, internal_key_id, output_key_id, address, script_pubkey FROM addresses WHERE output_key_id = ? LIMIT 1";
    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, output_key_id.data(), output_key_id.size(), SQLITE_STATIC);

        if (sqlite3_step(stmt) == SQLITE_ROW) {
            wallet::WalletKey key;
            key.spendable = !master_seed_.empty();

            // Get key_id (primary identifier)
            if (sqlite3_column_type(stmt, 0) == SQLITE_BLOB) {
                const void* blob = sqlite3_column_blob(stmt, 0);
                int blob_size = sqlite3_column_bytes(stmt, 0);
                if (blob_size == 20) {
                    std::memcpy(key.id.data(), blob, 20);
                }
            }

            // Get internal_key_id
            if (sqlite3_column_type(stmt, 1) == SQLITE_BLOB) {
                const void* blob = sqlite3_column_blob(stmt, 1);
                int blob_size = sqlite3_column_bytes(stmt, 1);
                if (blob_size == 20) {
                    wallet::KeyID internal_kid;
                    std::memcpy(internal_kid.data(), blob, 20);
                    key.internal_key_id = internal_kid;
                }
            }

            // Get output_key_id
            key.output_key_id = output_key_id;

            // Get scriptPubKey for derivation path lookup (Bitcoin Core semantics)
            // ⚠️ OWNERSHIP LOGIC - Uses scriptPubKey (consensus data), NOT address
            const unsigned char* spk_ptr = sqlite3_column_text(stmt, 4);
            if (spk_ptr) {
                std::string script_pubkey(reinterpret_cast<const char*>(spk_ptr));

                // Get derivation path for KeyOriginInfo
                auto path_opt = getDerivationPath(script_pubkey);
                if (path_opt.has_value()) {
                    // Parse KeyOriginInfo from path string like "m/86'/1448'/0'/0/12"
                    auto origin_opt = wallet::KeyOriginInfo::parsePathString(path_opt.value());
                    if (origin_opt.has_value()) {
                        key.origin = origin_opt.value();
                        // BIP32 fingerprint: first 4 bytes of HASH160(master_pubkey)
                        if (!master_seed_.empty()) {
                            try {
                                auto master = dinero::crypto::HDKeychain::fromSeed(master_seed_);
                                auto h160 = master.getHash160();
                                key.origin.fingerprint =
                                    (static_cast<uint32_t>(h160[0]) << 24) |
                                    (static_cast<uint32_t>(h160[1]) << 16) |
                                    (static_cast<uint32_t>(h160[2]) << 8)  |
                                     static_cast<uint32_t>(h160[3]);
                            } catch (...) {
                                key.origin.fingerprint = 0;
                            }
                        } else {
                            key.origin.fingerprint = 0;
                        }
                    }
                }
            }

            sqlite3_finalize(stmt);
            return key;
        }
        sqlite3_finalize(stmt);
    }

    return std::nullopt;
}

std::vector<wallet::WalletKey> WalletManager::GetAllKeys() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    std::vector<wallet::WalletKey> keys;

    if (!db_) {
        return keys;
    }

    const char* sql = "SELECT key_id, internal_key_id, output_key_id, address FROM addresses WHERE key_id IS NOT NULL";
    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            wallet::WalletKey key;
            key.spendable = !master_seed_.empty();

            // Get key_id
            if (sqlite3_column_type(stmt, 0) == SQLITE_BLOB) {
                const void* blob = sqlite3_column_blob(stmt, 0);
                int blob_size = sqlite3_column_bytes(stmt, 0);
                if (blob_size == 20) {
                    std::memcpy(key.id.data(), blob, 20);
                }
            }

            // Get internal_key_id if present
            if (sqlite3_column_type(stmt, 1) == SQLITE_BLOB) {
                const void* blob = sqlite3_column_blob(stmt, 1);
                int blob_size = sqlite3_column_bytes(stmt, 1);
                if (blob_size == 20) {
                    wallet::KeyID internal_kid;
                    std::memcpy(internal_kid.data(), blob, 20);
                    key.internal_key_id = internal_kid;
                }
            }

            // Get output_key_id if present
            if (sqlite3_column_type(stmt, 2) == SQLITE_BLOB) {
                const void* blob = sqlite3_column_blob(stmt, 2);
                int blob_size = sqlite3_column_bytes(stmt, 2);
                if (blob_size == 20) {
                    wallet::KeyID output_kid;
                    std::memcpy(output_kid.data(), blob, 20);
                    key.output_key_id = output_kid;
                }
            }

            keys.push_back(key);
        }
        sqlite3_finalize(stmt);
    }

    return keys;
}

bool WalletManager::AddKey(const wallet::WalletKey& key) {
    // Not implemented - keys are added via getNewAddress()
    // This method is here for interface compliance
    return false;
}

bool WalletManager::HaveMasterSeed() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    return !master_seed_.empty();
}

std::optional<std::vector<uint8_t>> WalletManager::GetMasterSeed() const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);
    if (master_seed_.empty()) {
        return std::nullopt;
    }
    return master_seed_;
}

std::optional<std::vector<uint8_t>> WalletManager::DerivePrivateKey(
    const wallet::KeyOriginInfo& origin) const {
    std::lock_guard<std::recursive_mutex> key_ownership(database_lifecycle_mutex_);

    if (master_seed_.empty()) {
        // Defensive recovery: try reloading seed from DB if wallet is currently unlocked.
        auto* self = const_cast<WalletManager*>(this);
        if (!self->wallet_locked_) {
            auto seed_opt = self->loadMasterSeed("");
            if (seed_opt.has_value()) {
                self->master_seed_ = seed_opt.value();
                WLOG_INFO("[DerivePrivateKey] Recovered master seed in-memory from database");
            }
        }

        if (master_seed_.empty()) {
            WLOG_ERR("[DerivePrivateKey] No master seed available");
            return std::nullopt;
        }
    }

    try {
        // Use BIP32Deriver (same engine as hd_wallet.cpp) for consistent derivation
        dinero::BIP32Deriver deriver(master_seed_.data(), master_seed_.size());

        // Path components have hardened bit (0x80000000) pre-set
        for (uint32_t component : origin.path) {
            if (component & 0x80000000) {
                deriver.deriveHardened(component & ~0x80000000);
            } else {
                deriver.deriveNormal(component);
            }
        }

        auto privkey = deriver.getPrivateKey();
        return std::vector<uint8_t>(privkey.begin(), privkey.end());

    } catch (const std::exception& e) {
        WLOG_ERR("[DerivePrivateKey] Failed to derive key: " + std::string(e.what()));
        return std::nullopt;
    }
}

} // namespace dinero
