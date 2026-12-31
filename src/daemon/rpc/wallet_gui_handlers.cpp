#include "daemon/rpc/wallet_gui_handlers.h"
#include "address/addr_codec.h"
#include "crypto/hd_keychain.h"
#include "crypto/hash.h"
#include "wallet/wallet_manager.h"
#include "wallet/taproot_keys.h" // Canonical TapTweak (ComputeTweakedPubkey)
#include "wallet/bip39.h"
#include "common/logger.h"
#include "consensus/coin_type.h"
#include "consensus/subsidy.h"
#include "external/bech32/bech32.hpp"  // For address decoding
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <stdexcept>
#include <openssl/crypto.h>  // For OPENSSL_cleanse
#include <openssl/rand.h>    // For secure random generation
#include <openssl/sha.h>     // For TapTweak tagged hash
#include <secp256k1.h>
#include <secp256k1_extrakeys.h>
#include <sqlite3.h>         // For wallet policy database operations

// Wallet encryption functions (Argon2id + AES-256-GCM)
namespace dinero {
namespace crypto {
    bool deriveKeyArgon2id(
        const std::string& password,
        const std::vector<uint8_t>& salt,
        int iterations,
        int memory_kb,
        int parallelism,
        std::array<uint8_t, 32>& output
    );

    std::vector<uint8_t> encryptAesGcm(
        const std::vector<uint8_t>& plaintext,
        const std::array<uint8_t, 32>& key,
        const std::vector<uint8_t>& nonce
    );

    std::vector<uint8_t> decryptAesGcm(
        const std::vector<uint8_t>& ciphertext,
        const std::array<uint8_t, 32>& key,
        const std::vector<uint8_t>& nonce
    );
}
}

namespace {

// Thin adapter — delegates to canonical TaprootKeys::ComputeTweakedPubkey
bool ComputeTaprootOutputKeyForRpc(const std::vector<uint8_t>& internal_xonly,
                                   std::array<uint8_t, 32>& output_key) {
    if (internal_xonly.size() != 32) {
        return false;
    }
    std::array<uint8_t, 32> internal_arr;
    std::copy(internal_xonly.begin(), internal_xonly.end(), internal_arr.begin());
    return dinero::TaprootKeys::ComputeTweakedPubkey(internal_arr, output_key);
}

std::optional<std::string> DeriveBip86FirstAddressFromSeed(const std::vector<uint8_t>& seed) {
    if (seed.size() != 64) {
        return std::nullopt;
    }

    constexpr uint32_t HARDENED = 0x80000000;
    constexpr uint32_t DINERO_COIN_TYPE = dinero::consensus::DINERO_COIN_TYPE;

    auto master_key = dinero::crypto::HDKeychain::fromSeed(seed);
    auto purpose_key = master_key.derive(86 | HARDENED);                // 86'
    auto coin_key = purpose_key.derive(DINERO_COIN_TYPE | HARDENED);    // 1448'
    auto account_key = coin_key.derive(0 | HARDENED);                   // 0'
    auto chain_key = account_key.derive(0);                             // external chain
    auto first_key = chain_key.derive(0);                               // index 0

    auto pubkey = first_key.getPublicKey();
    if (pubkey.size() != 33) {
        return std::nullopt;
    }

    std::vector<uint8_t> xonly_pubkey(pubkey.begin() + 1, pubkey.end());
    std::array<uint8_t, 32> output_key{};
    if (!ComputeTaprootOutputKeyForRpc(xonly_pubkey, output_key)) {
        return std::nullopt;
    }

    std::string hrp = dinero::HrpForActiveNetworkRef();
    if (hrp.empty()) {
        hrp = "din";
    }

    std::vector<uint8_t> witness_program(output_key.begin(), output_key.end());
    std::string address = bech32::Encode(hrp, 1, witness_program, bech32::Encoding::BECH32M);
    if (address.empty()) {
        return std::nullopt;
    }

    return address;
}

std::optional<uint32_t> DeriveMasterFingerprintFromSeed(const std::vector<uint8_t>& seed) {
    if (seed.size() != 64) {
        return std::nullopt;
    }

    auto master_key = dinero::crypto::HDKeychain::fromSeed(seed);
    auto master_pubkey = master_key.getPublicKey();
    auto fp_hash = din::crypto::HASH160(master_pubkey.data(), master_pubkey.size());

    uint32_t fingerprint =
        (static_cast<uint32_t>(fp_hash[0]) << 24) |
        (static_cast<uint32_t>(fp_hash[1]) << 16) |
        (static_cast<uint32_t>(fp_hash[2]) << 8) |
        static_cast<uint32_t>(fp_hash[3]);
    return fingerprint;
}

bool PersistWalletPolicyInOpenDb(sqlite3* db,
                                 const std::string& wallet_name,
                                 const std::string& policy,
                                 std::string* error_out) {
    if (!db) {
        if (error_out) {
            *error_out = "database handle is null";
        }
        return false;
    }

    auto set_error = [&](const std::string& msg) {
        if (error_out) {
            *error_out = msg;
        }
    };

    char* exec_err = nullptr;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, &exec_err) != SQLITE_OK) {
        std::string err = exec_err ? exec_err : sqlite3_errmsg(db);
        sqlite3_free(exec_err);
        set_error("BEGIN IMMEDIATE failed: " + err);
        return false;
    }

    auto rollback = [&]() {
        char* rb_err = nullptr;
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, &rb_err);
        sqlite3_free(rb_err);
    };

    sqlite3_stmt* stmt = nullptr;
    const char* upsert_sql = R"(
        INSERT INTO wallet_meta (id, name, network, wallet_policy)
        VALUES (1, ?, 'mainnet', ?)
        ON CONFLICT(id) DO UPDATE SET wallet_policy = excluded.wallet_policy
    )";

    if (sqlite3_prepare_v2(db, upsert_sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::string err = sqlite3_errmsg(db);
        rollback();
        set_error("prepare wallet_policy upsert failed: " + err);
        return false;
    }

    const std::string safe_wallet_name = wallet_name.empty() ? "default" : wallet_name;
    sqlite3_bind_text(stmt, 1, safe_wallet_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, policy.c_str(), -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        std::string err = sqlite3_errmsg(db);
        rollback();
        set_error("wallet_policy upsert failed: " + err);
        return false;
    }

    stmt = nullptr;
    const char* verify_sql = "SELECT wallet_policy FROM wallet_meta WHERE id = 1 LIMIT 1";
    if (sqlite3_prepare_v2(db, verify_sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::string err = sqlite3_errmsg(db);
        rollback();
        set_error("prepare wallet_policy verify failed: " + err);
        return false;
    }

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        rollback();
        set_error("wallet_policy verify failed: wallet_meta row id=1 missing");
        return false;
    }

    const char* policy_cstr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    const std::string persisted_policy = policy_cstr ? policy_cstr : "";
    sqlite3_finalize(stmt);

    if (persisted_policy != policy) {
        rollback();
        set_error("wallet_policy verify mismatch: expected '" + policy + "', got '" + persisted_policy + "'");
        return false;
    }

    exec_err = nullptr;
    if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, &exec_err) != SQLITE_OK) {
        std::string err = exec_err ? exec_err : sqlite3_errmsg(db);
        sqlite3_free(exec_err);
        rollback();
        set_error("COMMIT failed while persisting wallet_policy: " + err);
        return false;
    }

    return true;
}

bool PersistWalletPolicyWithRetry(dinero::WalletManager* wallet_manager,
                                  const std::string& wallet_name,
                                  const std::string& policy,
                                  const std::string& context,
                                  std::string* error_out) {
    std::string first_error;
    sqlite3* db = wallet_manager->getCurrentDatabase();
    if (PersistWalletPolicyInOpenDb(db, wallet_name, policy, &first_error)) {
        dinero::g_logger.info("[" + context + "] Persisted wallet_policy='" + policy + "'");
        return true;
    }

    dinero::g_logger.warning("[" + context + "] wallet_policy persistence failed on first attempt: " + first_error);

    try {
        wallet_manager->open(wallet_name);
    } catch (const std::exception& e) {
        std::string combined = first_error + "; reopen failed: " + std::string(e.what());
        if (error_out) {
            *error_out = combined;
        }
        return false;
    }

    std::string retry_error;
    db = wallet_manager->getCurrentDatabase();
    if (PersistWalletPolicyInOpenDb(db, wallet_name, policy, &retry_error)) {
        dinero::g_logger.info("[" + context + "] Persisted wallet_policy after reopen retry");
        return true;
    }

    const std::string final_error = retry_error.empty() ? first_error : retry_error;
    if (error_out) {
        *error_out = final_error;
    }
    return false;
}

void TryRollbackWalletCreate(dinero::WalletManager* wallet_manager, const std::string& wallet_name) {
    try {
        const std::string rollback_wallet = wallet_name + "__rollback_tmp";
        if (!wallet_manager->exists(rollback_wallet)) {
            wallet_manager->create(rollback_wallet);
        }
        wallet_manager->open(rollback_wallet);
        wallet_manager->remove(wallet_name);
    } catch (const std::exception& e) {
        dinero::g_logger.warning("[RpcRestoreWallet] Failed to rollback wallet: " + std::string(e.what()));
    }
}

}  // namespace

namespace dinero::rpc {

din::Json RpcCreateHDWallet(const din::Json& params, dinero::WalletManager* wallet_manager,
                            uint32_t birth_height) {
    din::Json result;
    
    try {
        // Check wallet manager
        if (!wallet_manager) {
            result["error"] = "Wallet manager not available";
            return result;
        }
        
        // Parse parameters
        // POSITIONAL PARAMETERS (from CLI):
        //   params[0] = wallet_name (string, REQUIRED)
        //   params[1] = word_count (int, optional, default: 12)
        //   params[2] = bip39_passphrase (string, optional)
        //   params[3] = encryption_password (string, optional)
        //   params[4] = policy (string, optional, default: "bip86")

        std::string wallet_name = "default";  // Fallback if not provided
        int word_count = 12;  // Default to 12 words (128 bits entropy)
        std::string bip39_passphrase = "";
        std::string encryption_password = "";
        std::string policy = "bip86";  // Default to BIP86 Taproot
        int initial_taproot_addresses = 1;
        bool name_from_first_address = false;
        bool wallet_created = false;

        if (params.isArray()) {
            // First parameter MUST be wallet name
            if (params.size() > 0 && params[0].isString()) {
                wallet_name = params[0].asString();
            }
            if (params.size() > 1 && params[1].isInt()) {
                word_count = params[1].asInt();
            }
            if (params.size() > 2 && params[2].isString()) {
                bip39_passphrase = params[2].asString();
            }
            if (params.size() > 3 && params[3].isString()) {
                encryption_password = params[3].asString();
            }
            if (params.size() > 4 && params[4].isString()) {
                policy = params[4].asString();
            }
        } else if (params.isObject()) {
            if (params.isMember("name")) wallet_name = params["name"].asString();
            if (params.isMember("word_count")) word_count = params["word_count"].asInt();
            if (params.isMember("passphrase")) bip39_passphrase = params["passphrase"].asString();
            if (params.isMember("password")) encryption_password = params["password"].asString();
            if (params.isMember("policy")) policy = params["policy"].asString();
            if (params.isMember("initial_taproot_addresses")) {
                if (!params["initial_taproot_addresses"].isInt()) {
                    result["error"] = "initial_taproot_addresses must be an integer from 1 to 20";
                    return result;
                }
                initial_taproot_addresses = params["initial_taproot_addresses"].asInt();
            }
            if (params.isMember("name_from_first_address")) {
                if (!params["name_from_first_address"].isBool()) {
                    result["error"] = "name_from_first_address must be a boolean";
                    return result;
                }
                name_from_first_address = params["name_from_first_address"].asBool();
            }
        }

        if (initial_taproot_addresses < 1 || initial_taproot_addresses > 20) {
            result["error"] = "initial_taproot_addresses must be an integer from 1 to 20";
            return result;
        }
        
        // Validate word count (12, 15, 18, 21, or 24)
        if (word_count != 12 && word_count != 15 && word_count != 18 && word_count != 21 && word_count != 24) {
            result["error"] = "Invalid word_count. Must be 12, 15, 18, 21, or 24";
            return result;
        }

        // Mainnet hardening: Taproot-only wallet policy from genesis.
        if (policy != "bip86") {
            result["error"] = "Invalid policy. Dinero mainnet only supports 'bip86' (Taproot from genesis)";
            return result;
        }

        // Creation establishes a new identity. An old override cannot authorize
        // replacement of a selected or inactive wallet and its durable owners.
        // Refuse before generating a new identity or changing wallet selection.
        // A mobile wallet derives its name below, after the first address
        // is available. Only check a caller-supplied name here.
        if (!name_from_first_address) {
            wallet_name = dinero::WalletManager::canonicalWalletName(wallet_name);
            if (wallet_name.empty()) {
                result["error"] = "Invalid wallet name";
                return result;
            }
            if (wallet_manager->exists(wallet_name)) {
                result["error"] = "Wallet already exists; choose a new wallet name: " + wallet_name;
                return result;
            }
        }

        // Complete every fallible cryptographic preflight before creating the
        // wallet database. A generation/derivation failure must not leave a
        // usable raw-seed wallet with no authoritative recovery material.
        auto generated_identity = dinero::WalletManager::GenerateBip39Identity(word_count, bip39_passphrase);
        const std::string mnemonic = generated_identity.Mnemonic();
        std::vector<uint8_t> seed = generated_identity.Seed();

        auto preflight_first_address = DeriveBip86FirstAddressFromSeed(seed);
        if (!preflight_first_address.has_value()) {
            result["error"] = "Failed to derive first BIP86 Taproot address from seed";
            return result;
        }

        auto master_fingerprint_opt = DeriveMasterFingerprintFromSeed(seed);
        if (!master_fingerprint_opt.has_value()) {
            result["error"] = "Failed to derive BIP32 master fingerprint";
            return result;
        }
        uint32_t master_fingerprint = master_fingerprint_opt.value();
        char fingerprint_hex[9];
        snprintf(fingerprint_hex, sizeof(fingerprint_hex), "%08x", master_fingerprint);
        std::string fingerprint(fingerprint_hex);
        std::string first_address = preflight_first_address.value();
        if (name_from_first_address) {
            // The mobile app names a wallet from its index-0 Taproot address.
            // Core must generate the phrase itself to seal a trustworthy fresh
            // birth height; deriving the name here lets mobile reopen that
            // very wallet after the phrase is saved in its encrypted vault.
            std::array<unsigned char,SHA256_DIGEST_LENGTH> name_hash{};
            SHA256(reinterpret_cast<const unsigned char*>(first_address.data()),
                   first_address.size(),name_hash.data());
            static constexpr char hex[]="0123456789abcdef";
            wallet_name="dinerodpi-";
            for(size_t i=0;i<8;++i) {
                wallet_name.push_back(hex[name_hash[i]>>4]);
                wallet_name.push_back(hex[name_hash[i]&15]);
            }
            if(wallet_manager->exists(wallet_name)) {
                result["error"]="Generated wallet identity already exists; retry creation";
                return result;
            }
        }

        // The creation owner also refuses existing unregistered files. The
        // first seed and recovery record precede registry publication.
        // A freshly generated identity cannot have received anything before
        // this height. Seal it so a full-archive node can enroll the wallet
        // without replaying the chain below it (#939). A restore never gets
        // here and never carries the record.
        wallet_manager->createFromGeneratedBip39(
            wallet_name, std::move(generated_identity), bip39_passphrase,
            birth_height ? std::optional<uint32_t>(birth_height) : std::nullopt);
        wallet_created = true;

        // Persist wallet_policy atomically on the active wallet DB.
        std::string policy_error;
        if (!PersistWalletPolicyWithRetry(wallet_manager, wallet_name, policy, "RpcCreateHDWallet", &policy_error)) {
            if (wallet_created) {
                TryRollbackWalletCreate(wallet_manager, wallet_name);
            }
            result["error"] = "Failed to persist wallet policy: " + policy_error;
            return result;
        }

        // Store birth_height = current chain tip for fast future restoration
        {
            sqlite3* wdb = wallet_manager->getCurrentDatabase();
            if (wdb) {
                const char* sql = "INSERT OR REPLACE INTO sync_meta (id, birth_height, gap_limit) VALUES (1, ?, 20)";
                sqlite3_stmt* stmt = nullptr;
                if (sqlite3_prepare_v2(wdb, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int(stmt, 1, static_cast<int>(birth_height));
                    sqlite3_step(stmt);
                    sqlite3_finalize(stmt);
                }
            }
            dinero::g_logger.info("Wallet birth_height set to " + std::to_string(birth_height));
        }

        // Encrypt wallet if password provided
        if (!encryption_password.empty()) {
            // The generated identity is already the durable seed. Encrypt that
            // same owner through the checked wallet transition, including live
            // policy, instead of writing a separate metadata-only envelope.
            if (!wallet_manager->storeUnencryptedWallet(wallet_name, seed, master_fingerprint, true)) {
                TryRollbackWalletCreate(wallet_manager, wallet_name);
                result["error"] = "Failed to store initial wallet metadata";
                return result;
            }
            try {
                wallet_manager->encryptWallet(encryption_password);
            } catch (...) {
                TryRollbackWalletCreate(wallet_manager, wallet_name);
                throw;
            }
            result["encrypted"] = true;
        } else {
            // Unencrypted wallet - still store metadata but mark as unencrypted
            if (!wallet_manager->storeUnencryptedWallet(
                wallet_name,
                seed,
                master_fingerprint,
                wallet_created
            )) {
                if (wallet_created) {
                    TryRollbackWalletCreate(wallet_manager, wallet_name);
                }
                result["error"] = "Failed to store unencrypted wallet metadata";
                return result;
            }
            result["encrypted"] = false;
        }

        // Persist canonical index-0 address via WalletManager so derivation metadata
        // is stored in DB (no sidecar files).
        std::string registered_address;
        std::vector<std::string> registered_addresses;
        {
            bool relock_after_registration = false;
            try {
                if (!encryption_password.empty()) {
                    wallet_manager->unlockWallet(encryption_password);
                    relock_after_registration = true;
                }

                std::string recovery_error;
                if (!wallet_manager->storeAuthoritativeBip39Mnemonic(
                        mnemonic, bip39_passphrase, &recovery_error)) {
                    if (relock_after_registration) {
                        wallet_manager->lockWallet();
                        relock_after_registration = false;
                    }
                    if (wallet_created) {
                        TryRollbackWalletCreate(wallet_manager, wallet_name);
                    }
                    result["error"] =
                        "Failed to bind authoritative BIP39 recovery material: " +
                        recovery_error;
                    return result;
                }

                registered_address = wallet_manager->getNewAddress("first", "taproot");
                if (registered_address.empty() || registered_address != first_address) {
                    throw std::runtime_error("First persisted Taproot address diverges from the seed");
                }
                registered_addresses.push_back(registered_address);
                for (int i = 1; i < initial_taproot_addresses; ++i) {
                    auto address = wallet_manager->getNewAddress("", "taproot");
                    if (address.empty()) {
                        throw std::runtime_error("Failed to register initial Taproot receive addresses");
                    }
                    registered_addresses.push_back(std::move(address));
                }

                if (relock_after_registration) {
                    wallet_manager->lockWallet();
                }
            } catch (...) {
                if (relock_after_registration) {
                    try {
                        wallet_manager->lockWallet();
                    } catch (...) {
                    }
                }
                if (wallet_created) {
                    TryRollbackWalletCreate(wallet_manager, wallet_name);
                }
                throw;
            }
        }

        if (registered_address.empty()) {
            if (wallet_created) {
                TryRollbackWalletCreate(wallet_manager, wallet_name);
            }
            result["error"] = "Failed to register first address in wallet database";
            return result;
        }

        if (registered_address != first_address) {
            if (wallet_created) {
                TryRollbackWalletCreate(wallet_manager, wallet_name);
            }
            result["error"] = "Invariant violation: persisted first address diverges from seed-derived BIP86 address";
            result["expected_first_address"] = first_address;
            result["actual_first_address"] = registered_address;
            return result;
        }

        first_address = registered_address;
        dinero::g_logger.info("[RpcCreateHDWallet] ✅ First address registered with derivation path: " + first_address);

        // Return success with mnemonic (GUI expects "mnemonic" not "seed_phrase")
        result["success"] = true;
        result["mnemonic"] = mnemonic;  // GUI expects this field name
        result["fingerprint"] = fingerprint;
        result["first_address"] = first_address;
        din::Json taproot_addresses(Json::arrayValue);
        for (const auto& address : registered_addresses) taproot_addresses.append(address);
        result["taproot_receive_addresses"] = std::move(taproot_addresses);
        result["word_count"] = word_count;
        result["wallet_name"] = wallet_name;
        result["policy"] = policy;  // BIP86
        result["backup_required"] = true;
        result["backup_acknowledged"] = false;
        result["passphrase_required"] = !bip39_passphrase.empty();
        
        dinero::g_logger.info("Created HD wallet: " + wallet_name + " with " + 
                             std::to_string(word_count) + " words");
        
    } catch (const std::exception& e) {
        result["error"] = std::string("HD wallet creation failed: ") + e.what();
        dinero::g_logger.error(result["error"].asString());
    }
    
    return result;
}

din::Json RpcRestoreWallet(const din::Json& params, dinero::WalletManager* wallet_manager) {
    din::Json result = din::obj();
    // Set for a copy of the open wallet: it is opened again if the copy fails.
    std::string source_wallet, unfinished_copy;
    
    try {
        // Check wallet manager
        if (!wallet_manager) {
            result["error"] = "Wallet manager not available";
            return result;
        }
        
        // Parse parameters
        // POSITIONAL PARAMETERS (from CLI):
        //   params[0] = wallet_name (string, REQUIRED)
        //   params[1] = mnemonic (string, REQUIRED)
        //   params[2] = bip39_passphrase (string, optional)
        //   params[3] = encryption_password (string, optional)
        //   params[4] = policy (string, optional, default: "bip86")
        //   params[5] = expected_first_address (string, optional safety guard)

        std::string wallet_name = "default";  // Fallback if not provided
        std::string mnemonic;
        std::string bip39_passphrase = "";
        std::string encryption_password = "";
        std::string policy = "bip86";  // Default to BIP86 Taproot
        std::string expected_first_address = "";
        bool skip_checksum = false;
        bool wallet_created = false;

        if (params.isArray()) {
            // First parameter is wallet name
            if (params.size() > 0 && params[0].isString()) {
                wallet_name = params[0].asString();
            }
            // Second parameter is mnemonic
            if (params.size() > 1 && params[1].isString()) {
                mnemonic = params[1].asString();
            }
            if (params.size() > 2 && params[2].isString()) {
                bip39_passphrase = params[2].asString();
            }
            if (params.size() > 3 && params[3].isString()) {
                encryption_password = params[3].asString();
            }
            if (params.size() > 4 && params[4].isString()) {
                policy = params[4].asString();
            }
            if (params.size() > 5 && params[5].isString()) {
                expected_first_address = params[5].asString();
            }
            // params[6]: skip_checksum (bool or string "true") — bypass BIP39 checksum for recovery
            if (params.size() > 6) {
                if (params[6].isBool()) {
                    skip_checksum = params[6].asBool();
                } else if (params[6].isString() && params[6].asString() == "true") {
                    skip_checksum = true;
                }
            }
        } else if (params.isObject()) {
            if (params.isMember("name")) wallet_name = params["name"].asString();
            if (params.isMember("mnemonic")) mnemonic = params["mnemonic"].asString();
            if (params.isMember("passphrase")) bip39_passphrase = params["passphrase"].asString();
            if (params.isMember("password")) encryption_password = params["password"].asString();
            if (params.isMember("policy")) policy = params["policy"].asString();
            if (params.isMember("expected_first_address")) {
                expected_first_address = params["expected_first_address"].asString();
            }
            if (params.isMember("skip_checksum")) skip_checksum = params["skip_checksum"].asBool();
        }

        // BIP44 gap limit: this many receive and change addresses are given out
        // below, so that wallet.rescanblockchain can find all historical UTXOs.
        constexpr int kGapLimit = 20;
        int receive_count = kGapLimit, change_count = kGapLimit;
        std::vector<uint8_t> master_seed;
        std::map<std::string, uint64_t> source_coins;

        // from_open_wallet: the new wallet gets the seed of the open one instead
        // of one from words. For a wallet from before private accounts, which
        // cannot be given one. The open wallet is only read.
        const bool from_open_wallet = params.isObject() && params.isMember("from_open_wallet") &&
                                      params["from_open_wallet"].isBool() && params["from_open_wallet"].asBool();
        if (from_open_wallet) {
            const auto refuse = [&](const char* error, const char* code) {
                result["error"] = error;
                result["error_code"] = code;
                return result;
            };
            if (!mnemonic.empty()) return refuse("Give either words or from_open_wallet", "wallet_copy_with_words");
            if (!wallet_manager->hasActiveWallet()) return refuse("No wallet is open", "wallet_not_open");
            if (!wallet_manager->getSetting("orchard_account_catalog_v1").empty())
                return refuse("This wallet can hold private coins itself; it needs no copy", "wallet_copy_not_needed");
            if (!encryption_password.empty() && !wallet_manager->isWalletEncrypted())
                return refuse("This wallet has no password", "wallet_has_no_password");
            auto seed = wallet_manager->ReadOwnSeed(encryption_password);
            if (!seed) return refuse("Wrong password", "wallet_password_wrong");
            master_seed = std::move(*seed);
            const int given_out = wallet_manager->getNextAddressIndex(0, 0);
            const auto first = DeriveBip86FirstAddressFromSeed(master_seed);
            if (given_out > 0 && (!first || !wallet_manager->isAddressMine(*first)))
                return refuse("The addresses of this wallet do not come from its seed", "wallet_copy_other_addresses");
            // The copy knows every address that this wallet has given out.
            receive_count = std::max(kGapLimit, given_out);
            change_count = std::max(kGapLimit, wallet_manager->getNextAddressIndex(0, 1));
            source_coins = wallet_manager->UnspentByScript();
            source_wallet = wallet_manager->current();
            // Its words come along if it has them. Many old wallets have none.
            if (const auto words = wallet_manager->loadAuthoritativeBip39Mnemonic(nullptr, &master_seed); words && !words->passphrase_required)
                mnemonic = words->mnemonic;
        } else if (mnemonic.empty()) {
            result["error"] = "Mnemonic is required";
            return result;
        } else if (!dinero::bip39::ValidateMnemonic(mnemonic)) {
            if (!skip_checksum) {
                result["error"] = "Invalid BIP39 mnemonic (checksum failed)";
                return result;
            }
            // Checksum bypass requested — warn but proceed with derivation.
            // BIP39 seed derivation (PBKDF2) works regardless of checksum validity.
            dinero::g_logger.warning("[RpcRestoreWallet] BIP39 checksum FAILED but skip_checksum=true — proceeding with recovery");
            result["checksum_warning"] = "BIP39 checksum is invalid — mnemonic may have a typo";
        }

        // Mainnet hardening: Taproot-only wallet policy from genesis.
        if (policy != "bip86") {
            result["error"] = "Invalid policy. Dinero mainnet only supports 'bip86' (Taproot from genesis)";
            return result;
        }

        // Step 1 (pre-DB invariant): Convert mnemonic to seed and derive first address
        // BEFORE creating/opening wallet DB state.
        if (!from_open_wallet &&
            !dinero::bip39::MnemonicToSeed(mnemonic, bip39_passphrase, master_seed, skip_checksum)) {
            result["error"] = "Failed to derive seed from mnemonic";
            return result;
        }

        const auto preflight_first_address = DeriveBip86FirstAddressFromSeed(master_seed);
        // The BIP32 master fingerprint of this phrase: the same value creating
        // the wallet reported, so the restored copy is recognisable as it.
        const auto restored_fingerprint = DeriveMasterFingerprintFromSeed(master_seed);
        if (!preflight_first_address.has_value()) {
            result["error"] = "Failed to derive first BIP86 Taproot address from mnemonic";
            return result;
        }

        // Optional identity guard: fail before any wallet DB write if caller
        // supplied an expected address and it does not match mnemonic-derived index 0.
        if (!expected_first_address.empty() && preflight_first_address.value() != expected_first_address) {
            result["error"] = "Restored first address does not match expected_first_address (mnemonic/passphrase mismatch)";
            result["expected_first_address"] = expected_first_address;
            result["actual_first_address"] = preflight_first_address.value();
            return result;
        }

        // Restore always creates a separate wallet. Legacy replace_existing
        // arguments are accepted for compatibility but cannot authorize an overwrite.
        // One name for every later step and for the reply: the name the
        // wallet is stored under (registry row and wallet file).
        wallet_name = dinero::WalletManager::canonicalWalletName(wallet_name);
        if (wallet_name.empty()) {
            result["error"] = "Invalid wallet name";
            return result;
        }
        if (wallet_manager->exists(wallet_name)) {
            result["error"] = "Wallet already exists: " + wallet_name +
                ". Restore under a new wallet name; existing wallets cannot be overwritten.";
            return result;
        }

        // The creation owner also rejects an existing file, including one not
        // enrolled in the registry. Only this recovery seed is initialized.
        if (from_open_wallet) unfinished_copy = wallet_name;
        if (mnemonic.empty()) wallet_manager->createFromSeed(wallet_name, master_seed);
        else wallet_manager->createFromBip39(wallet_name, mnemonic, bip39_passphrase, skip_checksum);
        wallet_created = true;
        wallet_manager->open(wallet_name);
        // The restored wallet gets its P2MR master now, before any encryption
        // below wraps it (open() itself writes nothing).
        wallet_manager->ensureRecoveredPqMaster();

        std::string policy_error;
        if (!PersistWalletPolicyWithRetry(wallet_manager, wallet_name, policy, "RpcRestoreWallet", &policy_error)) {
            if (from_open_wallet) throw std::runtime_error("wallet policy: " + policy_error);
            if (wallet_created) {
                TryRollbackWalletCreate(wallet_manager, wallet_name);
            }
            result["error"] = "Failed to persist wallet policy: " + policy_error;
            return result;
        }

        const bool recovery_material_stored = !skip_checksum && !mnemonic.empty();

        // Reset birthday to 0 so rescan covers full chain history.
        // The restored seed may have been used before this wallet was created.
        wallet_manager->setBirthdayHeight(0);

        // Step 3: Generate and persist addresses for rescan discovery.
        // Without this, only index-0 would be in watch_scripts and the rescan
        // would miss every UTXO sent to addresses at index 1, 2, 3, ...
        std::vector<std::string> restored_addresses;

        // BIP86-only: generate Taproot addresses exclusively.
        std::string address_type = "taproot";

        // Generate and persist first address
        std::string first_address = wallet_manager->getNewAddress("", address_type);
        if (first_address.empty()) {
            if (from_open_wallet) throw std::runtime_error("address 0 is unavailable");
            result["error"] = "Failed to generate address 0";
            return result;
        }

        // Invariant: index-0 address generated from persisted wallet state must
        // match the mnemonic-derived preflight address.
        if (first_address != preflight_first_address.value()) {
            if (from_open_wallet) throw std::runtime_error("the first address differs");
            if (wallet_created) {
                TryRollbackWalletCreate(wallet_manager, wallet_name);
            }
            result["error"] = "Invariant violation: wallet-derived first address diverges from mnemonic-derived BIP86 address";
            result["expected_first_address"] = preflight_first_address.value();
            result["actual_first_address"] = first_address;
            return result;
        }
        restored_addresses.push_back(first_address);

        // Pre-derive remaining external (receive) addresses up to gap limit.
        // Each getNewAddress() call persists the address + watch_script to DB.
        for (int i = 1; i < receive_count; ++i) {
            std::string addr = wallet_manager->getNewAddress("", address_type);
            if (addr.empty()) {
                // A copy that misses an address of the old wallet could miss its coins.
                if (from_open_wallet) throw std::runtime_error("address " + std::to_string(i) + " is unavailable");
                dinero::g_logger.warn("Restore: failed to derive external address at index " + std::to_string(i));
                break;
            }
            restored_addresses.push_back(addr);
        }

        // Pre-derive internal (change) addresses up to gap limit.
        for (int i = 0; i < change_count; ++i) {
            std::string change_addr = wallet_manager->getNewChangeAddress("", address_type);
            if (change_addr.empty()) {
                if (from_open_wallet) throw std::runtime_error("change address " + std::to_string(i) + " is unavailable");
                dinero::g_logger.warn("Restore: failed to derive change address at index " + std::to_string(i));
                break;
            }
        }

        dinero::g_logger.info("Restore: derived " + std::to_string(restored_addresses.size()) +
                              " external + " + std::to_string(change_count) + " change addresses for rescan discovery");

        // Coins of the open wallet that its seed does not give (imported keys,
        // contracts): the copy cannot have them, they stay where they are.
        if (from_open_wallet) {
            wallet_manager->EraseOwnScripts(source_coins);
            uint64_t left = 0;
            for (const auto& [script, amount] : source_coins) left += amount;
            result["copied_from"] = source_wallet;
            result["coins_not_copied"] = double(left) / dinero::ConsensusSubsidy::UNA_PER_DIN;
        }

        std::string fingerprint;
        if (restored_fingerprint.has_value()) {
            char fingerprint_hex[9];
            snprintf(fingerprint_hex, sizeof(fingerprint_hex), "%08x", restored_fingerprint.value());
            fingerprint = fingerprint_hex;
            wallet_manager->rememberFingerprint(wallet_name, restored_fingerprint.value());
        }

        // Encrypt wallet if password provided.
        if (!encryption_password.empty()) {
            wallet_manager->encryptWallet(encryption_password);
        }

        // Return success
        unfinished_copy.clear();
        result["success"] = true;
        result["encrypted"] = !encryption_password.empty();
        result["fingerprint"] = fingerprint;
        result["first_address"] = restored_addresses[0];
        result["addresses_restored"] = static_cast<int>(restored_addresses.size());
        result["wallet_name"] = wallet_name;
        result["policy"] = policy;  // BIP86
        result["backup_required"] = recovery_material_stored;
        result["backup_acknowledged"] = false;
        result["mnemonic_exportable"] = recovery_material_stored;
        result["passphrase_required"] = !bip39_passphrase.empty();

        // Return all pre-derived addresses (gap limit coverage for rescan)
        din::Json addresses_array;
        for (const auto& addr : restored_addresses) {
            addresses_array.append(addr);
        }
        result["addresses"] = addresses_array;
        result["gap_limit"] = kGapLimit;

        dinero::g_logger.info("✅ Restored HD wallet: " + wallet_name + " from " +
                              (from_open_wallet ? "wallet " + source_wallet : "mnemonic") + " (addresses persisted)");
        
    } catch (const std::exception& e) {
        if (!unfinished_copy.empty()) try {
            // Nothing but this copy has the name: it was refused above otherwise.
            if (wallet_manager->current() != source_wallet) wallet_manager->open(source_wallet);
            if (wallet_manager->exists(unfinished_copy)) wallet_manager->remove(unfinished_copy);
        } catch (const std::exception& undo) {
            dinero::g_logger.error("An unfinished wallet copy was left behind: " + std::string(undo.what()));
        }
        result["error"] = std::string("Wallet restoration failed: ") + e.what();
        dinero::g_logger.error(result["error"].asString());
    }
    
    return result;
}

din::Json RpcExportMnemonic(const din::Json& params, dinero::WalletManager* wallet_manager) {
    din::Json result;
    
    try {
        // Check wallet manager
        if (!wallet_manager) {
            result["error"] = "Wallet manager not available";
            return result;
        }
        
        // Parse parameters
        std::string wallet_name = "default";  // Default to currently open wallet
        
        if (params.isArray() && params.size() > 0 && params[0].isString()) {
            wallet_name = params[0].asString();
        } else if (params.isObject() && params.isMember("name")) {
            wallet_name = params["name"].asString();
        }
        
        // Check if wallet exists
        if (!wallet_manager->exists(wallet_name)) {
            result["error"] = "Wallet not found: " + wallet_name;
            return result;
        }
        
        // Open wallet (open() handles already-open state)
        wallet_manager->open(wallet_name);
        
        result["error"] = "Mnemonic export is unavailable: runtime wallets do not persist mnemonic sidecar files.";
        result["suggestion"] = "Use your original offline seed backup from wallet creation/restore.";
        return result;
        
    } catch (const std::exception& e) {
        result["error"] = std::string("Mnemonic export failed: ") + e.what();
        dinero::g_logger.error(result["error"].asString());
    }
    
    return result;
}

} // namespace dinero::rpc
