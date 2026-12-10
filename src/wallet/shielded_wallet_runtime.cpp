#include "consensus/shielded/compact.h"
#include "wallet/wallet_paths.h"
#include "wallet/private_covenant_descriptor.h"
/**
 * Wallet-scoped runtime helpers for the v5 shielded pool.
 *
 * Keeps the shielded note DB and wallet-side commitment tree separate from
 * the low-level proving library so dinero_shielded stays testable without
 * WalletManager.
 */

#include "consensus/shielded/resource_limits.h"
#include "consensus/shielded/shielded_circuit.h"
#include "consensus/shielded/pedersen_commit.h"
#include "wallet/shielded_wallet_ops.h"
#include "wallet/shielded_derivation.h"

#include "consensus/chainparams.h"
#include "consensus/shielded/binding_sig.h"
#include "consensus/shielded/bundle_builder.h"
#include "consensus/shielded/pedersen_generators.h"
#include "consensus/shielded/shielded_serialization.h"
#include "wallet/wallet_manager.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace dinero::wallet::shielded_ops {

namespace sh = consensus::shielded;
namespace shdrv = ::dinero::wallet::shielded;

namespace {

struct ScopedAccountKeys {
    shdrv::ShieldedAccountKeys* keys = nullptr;

    explicit ScopedAccountKeys(shdrv::ShieldedAccountKeys& input)
        : keys(&input) {}
    ScopedAccountKeys(const ScopedAccountKeys&) = delete;
    ScopedAccountKeys& operator=(const ScopedAccountKeys&) = delete;
    ~ScopedAccountKeys() {
        if (keys != nullptr) OPENSSL_cleanse(keys, sizeof(*keys));
    }
};

// Audit Critical #1: decide whether wallet-built shielded proofs must be
// cv-bound (0x03/0x04). A tx attached now is expected to be mined in the NEXT
// block (tip + 1); it must be cv-bound iff that height is at/above the
// activation height. While activation defaults to UINT32_MAX this is always
// false (tip+1 can never reach UINT32_MAX), so the runtime behavior is
// unchanged until a real activation height is configured.
//
// BOUNDARY CAVEAT: this predicts the mining height as tip+1. A tx built just
// below the boundary but actually mined at/above the activation height (delay,
// reorg, or simply not landing in the very next block) carries a legacy proof
// and will be rejected at consensus (version-byte mismatch) — and vice-versa
// for a cv-bound tx that lands in a pre-activation block. The mempool/submit
// path re-validates at the real next-block height (ValidateShieldedBundle), so
// such a tx is rejected (not silently mis-accepted) and must be rebuilt.
bool CvBoundForMiningAtTip(uint32_t tip_height) {
    const uint64_t target_height = static_cast<uint64_t>(tip_height) + 1;
    return target_height >=
           static_cast<uint64_t>(dinero::Params().shielded_cv_binding_activation_height);
}

bool SpendAuthForMiningAtTip(uint32_t tip_height) {
    const uint64_t target_height = static_cast<uint64_t>(tip_height) + 1;
    const uint32_t activation =
        dinero::Params().shielded_spend_auth_activation_height;
    return activation != UINT32_MAX && target_height >= activation;
}

std::optional<OutgoingViewEmissionContext> OutgoingContextForCurrentTip(
    dinero::WalletManager& wallet, std::string& error) {
    const auto& params = dinero::Params();
    const uint32_t tip = wallet.getBlockchainHeight();
    if (!shdrv::IsOutgoingActivationPolicyValid(
            params.shielded_spend_auth_activation_height,
            params.shielded_outgoing_recovery_activation_height)) {
        error = "invalid_outgoing_recovery_activation_policy";
        return std::nullopt;
    }
    const bool active = shdrv::IsOutgoingRuleActive(
                            tip, params.shielded_spend_auth_activation_height) &&
                        shdrv::IsOutgoingRuleActive(
                            tip, params.shielded_outgoing_recovery_activation_height);
    if (!active) return std::nullopt;

    auto seed = wallet.GetMasterSeed();
    if (!seed || seed->size() != 64) {
        error = "unlocked 64-byte master seed required for outgoing recovery";
        return std::nullopt;
    }
    try {
        // Current shielded construction is account-0 scoped. When account
        // selection becomes user-facing, the originating account id must be
        // persisted per note and supplied here rather than guessed.
        auto keys = shdrv::DeriveShieldedAccount(seed->data(), seed->size(), 0);
        ScopedAccountKeys keys_guard(keys);
        OutgoingViewEmissionContext context;
        context.ovk = keys.ovk;
        context.current_tip_height = tip;
        context.spend_auth_activation_height =
            params.shielded_spend_auth_activation_height;
        context.outgoing_activation_height =
            params.shielded_outgoing_recovery_activation_height;
        OPENSSL_cleanse(seed->data(), seed->size());
        return context;
    } catch (const std::exception& e) {
        OPENSSL_cleanse(seed->data(), seed->size());
        error = std::string("failed to derive outgoing viewing key: ") + e.what();
        return std::nullopt;
    }
}

// Expected shielded-address HRP for the active chain (spec §7.1 network
// match). A recipient address whose HRP differs must be rejected before
// any tx work.
const char* ExpectedShieldedHrp() {
    namespace shdrv = ::dinero::wallet::shielded;
    switch (dinero::GetActiveChain()) {
        case dinero::Chain::MAINNET: return shdrv::kHrpMainnet;
        case dinero::Chain::TESTNET: return shdrv::kHrpTestnet;
        case dinero::Chain::REGTEST: return shdrv::kHrpRegtest;
    }
    return shdrv::kHrpMainnet;
}

struct OwnedAddressedRecipient {
    AddressedRecipient recipient;
    sh::Hash spend_secret{};
    sh::Hash nullifier_key{};
    sh::Hash d_packed{};

    ~OwnedAddressedRecipient() {
        OPENSSL_cleanse(spend_secret.data(), spend_secret.size());
        OPENSSL_cleanse(nullifier_key.data(), nullifier_key.size());
    }
};

struct RecipientScanAuthority {
    sh::Hash ivk{};
    sh::Hash ak{};
    sh::Hash nvk{};
    sh::Hash ask{};
    bool has_spend_authority = false;

    ~RecipientScanAuthority() {
        OPENSSL_cleanse(this, sizeof(*this));
    }
};

struct ScopedViewingHashes {
    std::vector<sh::Hash> values;

    ScopedViewingHashes() = default;
    explicit ScopedViewingHashes(std::vector<sh::Hash> input)
        : values(std::move(input)) {}
    ScopedViewingHashes(const ScopedViewingHashes&) = delete;
    ScopedViewingHashes& operator=(const ScopedViewingHashes&) = delete;
    ~ScopedViewingHashes() {
        for (auto& value : values) {
            OPENSSL_cleanse(value.data(), value.size());
        }
    }
};

std::vector<RecipientScanAuthority> GetRecipientScanAuthorities(
    dinero::WalletManager& wallet) {
    auto viewers = wallet.GetShieldedRecipientViewingAuthorities();
    std::vector<RecipientScanAuthority> out;
    out.reserve(viewers.size());
    for (const auto& viewer : viewers) {
        out.push_back({viewer.ivk, viewer.ak, viewer.nvk, {}, false});
    }
    for (auto& viewer : viewers) {
        OPENSSL_cleanse(&viewer, sizeof(viewer));
    }
    auto seed = wallet.GetMasterSeed();
    if (!seed || seed->size() != 64) return out;
    try {
        for (std::size_t account = 0; account < out.size(); ++account) {
            auto keys = shdrv::DeriveShieldedAccount(
                seed->data(), seed->size(), static_cast<uint32_t>(account));
            ScopedAccountKeys keys_guard(keys);
            out[account].ask = keys.ask;
            out[account].has_spend_authority = true;
        }
    } catch (...) {
        for (auto& authority : out) {
            OPENSSL_cleanse(authority.ask.data(), authority.ask.size());
            authority.has_spend_authority = false;
        }
    }
    OPENSSL_cleanse(seed->data(), seed->size());
    return out;
}

std::optional<OwnedAddressedRecipient> DeriveFreshOwnedRecipient(
    dinero::WalletManager& wallet, uint64_t value_una, std::string& error) {
    auto seed = wallet.GetMasterSeed();
    if (!seed || seed->size() != 64) {
        error = "unlocked 64-byte master seed required for addressed self output";
        return std::nullopt;
    }
    uint64_t j = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char*>(&j), sizeof(j)) != 1) {
        OPENSSL_cleanse(seed->data(), seed->size());
        error = "failed to generate shielded diversifier index";
        return std::nullopt;
    }
    try {
        namespace shdrv = ::dinero::wallet::shielded;
        auto keys = shdrv::DeriveShieldedAccount(seed->data(), seed->size(), 0);
        ScopedAccountKeys keys_guard(keys);
        OPENSSL_cleanse(seed->data(), seed->size());
        auto address = shdrv::DeriveDiversifiedAddress(
            keys, j, ExpectedShieldedHrp());
        auto spend = shdrv::DeriveDiversifiedSpendKey(
            keys.ask, keys.ak, address.d);
        OwnedAddressedRecipient out;
        out.recipient.d = address.d;
        out.recipient.pk_d = address.pk_d;
        out.recipient.pk_d_spend = address.pk_d_spend;
        out.recipient.nfk_commitment = address.nfk_commitment;
        out.recipient.value_una = value_una;
        out.spend_secret = spend.s;
        out.nullifier_key = shdrv::DeriveDiversifiedNullifierKey(
            keys.nvk, address.d);
        std::memcpy(out.d_packed.data(), address.d.data(), address.d.size());
        OPENSSL_cleanse(spend.s.data(), spend.s.size());
        return out;
    } catch (const std::exception& e) {
        OPENSSL_cleanse(seed->data(), seed->size());
        error = std::string("failed to derive addressed self output: ") + e.what();
        return std::nullopt;
    }
}

struct ShieldedRuntime {
    std::string       store_path;
    ShieldedNoteStore store;
    sh::CommitmentTree tree;
};

std::mutex                       g_runtime_mutex;
std::unique_ptr<ShieldedRuntime> g_runtime;

// Every public runtime entry pins the selected wallet before serializing the
// process-wide runtime. Keep this member order: releasing the runtime before
// the database lease also preserves the worker's wallet -> runtime lock order.
// Nested worker/rescan calls share an outer lease's transaction ownership.
class RuntimeWalletLock {
public:
    explicit RuntimeWalletLock(dinero::WalletManager& wallet)
        : database_(wallet.AcquireDatabaseLease()), runtime_(g_runtime_mutex) {}
private:
    std::unique_ptr<dinero::WalletManager::DatabaseLease> database_;
    std::lock_guard<std::mutex> runtime_;
};

// Fails CLOSED — see the twin in shielded_wallet_ops.cpp. An ignored
// RAND_bytes failure leaves the buffer all-zero, and this feeds cv blinding
// factors and range-proof nonces; zero rcv makes cv = value*V, brute-forceable,
// on a bundle that still verifies.
sh::Hash RandomHash() {
    sh::Hash h{};
    if (RAND_bytes(h.data(), sh::HASH_BYTES) != 1) {
        throw std::runtime_error("shielded: RAND_bytes failed (refusing to "
                                 "build a bundle with zero blinding)");
    }
    return h;
}

// See shielded_wallet_ops.cpp for the Phase 2 wave 4 byte-order fix.
sh::Hash ValueToHash(uint64_t v) {
    sh::Hash h{};
    for (int i = 0; i < 8; ++i) {
        h[31 - i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
    }
    return h;
}

bool HasOwnedNoteCommitment(const ShieldedNoteStore& store, const sh::Hash& commitment) {
    const auto notes = store.ListAll();
    return std::any_of(notes.begin(), notes.end(), [&](const ShieldedNote& note) {
        return note.commitment == commitment;
    });
}

std::optional<uint64_t> FindLeafIndex(const std::vector<sh::Hash>& leaves,
                                      const sh::Hash& commitment) {
    for (uint64_t i = 0; i < leaves.size(); ++i) {
        if (leaves[i] == commitment) return i;
    }
    return std::nullopt;
}

struct RecognizedOwnedNote {
    shdrv::NotePlaintext plaintext{};
    sh::Hash secret_key{};
    sh::Hash nullifier_key{};
    sh::Hash public_key{};
    sh::Hash d_packed{};
    NoteKeyScheme key_scheme = NoteKeyScheme::LegacySenderKey;

    ~RecognizedOwnedNote() {
        OPENSSL_cleanse(&plaintext, sizeof(plaintext));
        OPENSSL_cleanse(secret_key.data(), secret_key.size());
        OPENSSL_cleanse(nullifier_key.data(), nullifier_key.size());
    }
};

// A confirmed-block notification and a historical rescan must recognize the
// same note under the same key convention.  Keeping this in one function is
// load-bearing: the spend-authority rollout originally taught only the live
// scan about recipient-derived keys, which made those notes disappear after a
// restore/rescan even though ordinary block processing had found them.
std::optional<RecognizedOwnedNote> RecognizeOwnedNote(
    const sh::ShieldedOutput& output,
    const std::vector<RecipientScanAuthority>& authorities,
    uint32_t output_height) {

    shdrv::EncryptedNote enc{};
    if (output.encrypted_note.size() == shdrv::kEncryptedNoteBytes) {
        std::memcpy(enc.data(), output.encrypted_note.data(), enc.size());
    } else if (output.encrypted_note.size() == shdrv::kOutgoingEnvelopeBytes &&
               output.encrypted_note[0] == shdrv::kOutgoingEnvelopeVersion) {
        const auto& params = dinero::Params();
        if (!shdrv::IsOutgoingRuleActive(
                output_height,
                params.shielded_spend_auth_activation_height) ||
            !shdrv::IsOutgoingRuleActive(
                output_height,
                params.shielded_outgoing_recovery_activation_height)) {
            return std::nullopt;
        }
        std::memcpy(enc.data(), output.encrypted_note.data() + 1, enc.size());
    } else {
        return std::nullopt;
    }
    const bool auth_active = sh::AuthResourcesActive(
        output_height, dinero::Params().shielded_spend_auth_activation_height);
    for (const auto& authority : authorities) {
        auto plaintext = shdrv::TryDecryptNoteForViewer(authority.ivk, enc);
        if (!plaintext) continue;

        RecognizedOwnedNote recognized;
        recognized.plaintext = *plaintext;
        std::memcpy(recognized.d_packed.data(), plaintext->d.data(),
                    plaintext->d.size());
        const sh::Hash value_h = ValueToHash(plaintext->value_una);

        if (!auth_active) {
            // Legacy sender-chosen authority is recognized only before the
            // cutover. Accepting this convention afterward would credit a
            // note that the required Auth spend circuit can never open.
            recognized.secret_key = shdrv::DeriveNoteSpendKey(plaintext->rcm);
            recognized.nullifier_key = recognized.secret_key;
            recognized.public_key = sh::PoseidonHash2(recognized.secret_key,
                                                       sh::Hash{});
            if (sh::NoteCommitment(recognized.d_packed, recognized.public_key,
                                   value_h, plaintext->rcm) == output.commitment) {
                recognized.key_scheme = NoteKeyScheme::LegacySenderKey;
                return recognized;
            }
            // AEAD success identifies the viewing key. A commitment mismatch
            // is malformed data, not a reason to try an Auth interpretation
            // before its consensus boundary.
            return std::nullopt;
        }

        // Recipient-bound authority. Full-viewing material derives the public
        // spend key and private nullifier-view key, but not the spend scalar.
        const sh::Hash spend_public =
            shdrv::DeriveDiversifiedSpendPublicKey(authority.ak, plaintext->d);
        recognized.nullifier_key = shdrv::DeriveDiversifiedNullifierKey(
            authority.nvk, plaintext->d);
        const sh::Hash nfk_commitment =
            shdrv::NullifierKeyCommitment(recognized.nullifier_key);
        recognized.public_key = sh::AuthRecipientCommitmentKey(
            spend_public, nfk_commitment);
        if (authority.has_spend_authority) {
            auto diversified = shdrv::DeriveDiversifiedSpendKey(
                authority.ask, authority.ak, plaintext->d);
            recognized.secret_key = diversified.s;
            OPENSSL_cleanse(diversified.s.data(), diversified.s.size());
        }
        if (sh::NoteCommitment(recognized.d_packed, recognized.public_key,
                               value_h, plaintext->rcm) == output.commitment) {
            recognized.key_scheme = NoteKeyScheme::Auth;
            return recognized;
        }
        const auto covenant_height = dinero::Params().shielded_private_covenant_activation_height;
        if (covenant_height != UINT32_MAX && output_height >= covenant_height) {
            const auto descriptor = DecodePrivateCovenantDescriptor(plaintext->memo);
            if (descriptor && PrivateCovenantFundingValue(*descriptor) == plaintext->value_una) {
                const auto locked_key = sh::PrivateCovenantOwnershipKey(recognized.public_key,
                    PrivateCovenantDescriptorRoot(*descriptor), descriptor->minimum_height);
                if (sh::NoteCommitment(recognized.d_packed, locked_key, value_h, plaintext->rcm) == output.commitment) {
                    recognized.public_key = locked_key;
                    recognized.key_scheme = NoteKeyScheme::PrivateCovenant;
                    return recognized;
                }
            }
        }
        OPENSSL_cleanse(recognized.secret_key.data(),
                        recognized.secret_key.size());
        OPENSSL_cleanse(recognized.nullifier_key.data(),
                        recognized.nullifier_key.size());

        // AEAD success identifies the viewing key.  A commitment mismatch is
        // malformed/tampered output data, not a reason to try another account.
        return std::nullopt;
    }
    return std::nullopt;
}

bool HydrateSpendAuthority(dinero::WalletManager& wallet,
                           ShieldedNote& note,
                           std::string& error) {
    if (note.key_scheme == NoteKeyScheme::LegacySenderKey) return true;
    // Never trust persisted/cached spend authority, including rows from an
    // earlier development build. Every auth spend requires the unlocked seed.
    OPENSSL_cleanse(note.secret_key.data(), note.secret_key.size());

    shdrv::Diversifier d{};
    std::copy_n(note.d.begin(), d.size(), d.begin());
    auto authorities = GetRecipientScanAuthorities(wallet);
    bool had_unlocked_authority = false;
    for (const auto& authority : authorities) {
        if (!authority.has_spend_authority) continue;
        had_unlocked_authority = true;
        try {
            const auto nfk = shdrv::DeriveDiversifiedNullifierKey(
                authority.nvk, d);
            if (nfk != note.nullifier_key) continue;
            auto diversified = shdrv::DeriveDiversifiedSpendKey(
                authority.ask, authority.ak, d);
            auto ownership = sh::AuthRecipientCommitmentKey(
                diversified.pk_d, shdrv::NullifierKeyCommitment(nfk));
            if (note.key_scheme == NoteKeyScheme::PrivateCovenant) {
                const auto descriptor = DecodePrivateCovenantDescriptor(note.covenant_memo);
                if (!descriptor) { error = "private_covenant_descriptor_missing"; return false; }
                ownership = sh::PrivateCovenantOwnershipKey(ownership,
                    PrivateCovenantDescriptorRoot(*descriptor), descriptor->minimum_height);
            }
            if (ownership != note.public_key) {
                OPENSSL_cleanse(diversified.s.data(), diversified.s.size());
                continue;
            }
            note.secret_key = diversified.s;
            OPENSSL_cleanse(diversified.s.data(), diversified.s.size());
            return true;
        } catch (...) {
            continue;
        }
    }
    error = had_unlocked_authority
        ? "recipient_bound_spend_authority_not_found"
        : "wallet_unlock_required_for_recipient_bound_spend";
    return false;
}

std::optional<OutgoingShieldedNote> RecognizeOutgoingNote(
    const sh::ShieldedOutput& output,
    const std::vector<sh::Hash>& wallet_ovks,
    uint32_t observation_height,
    const std::string& txid,
    bool confirmed) {
    if (output.encrypted_note.size() != shdrv::kOutgoingEnvelopeBytes) {
        return std::nullopt;
    }
    shdrv::OutgoingPublicOutput public_output;
    public_output.commitment = output.commitment;
    public_output.value_commitment = output.cv;
    const auto& params = dinero::Params();
    for (const auto& ovk : wallet_ovks) {
        auto recovered = shdrv::RecoverOutgoingNote(
            ovk, public_output, output.encrypted_note, observation_height,
            params.shielded_spend_auth_activation_height,
            params.shielded_outgoing_recovery_activation_height);
        if (recovered.verdict != shdrv::OutgoingRecoveryVerdict::Ok) continue;

        OutgoingShieldedNote note;
        note.commitment = output.commitment;
        note.recipient_address_payload = recovered.note.recipient_address_payload;
        note.value_una = recovered.note.value_una;
        note.memo = recovered.note.memo;
        note.txid = txid;
        note.confirmed = confirmed;
        note.created_height = observation_height;
        note.confirmed_height = confirmed ? observation_height : 0;
        return note;
    }
    return std::nullopt;
}

bool PersistOutgoingNotes(ShieldedNoteStore& store,
                          const sh::ShieldedBundle& bundle,
                          const std::vector<sh::Hash>& wallet_ovks,
                          uint32_t observation_height,
                          const std::string& txid,
                          bool confirmed) {
    for (const auto& output : bundle.outputs) {
        auto outgoing = RecognizeOutgoingNote(output, wallet_ovks,
                                               observation_height, txid,
                                               confirmed);
        if (outgoing && !store.UpsertOutgoingNote(*outgoing)) return false;
    }
    return true;
}

bool PersistProvisionalOutgoingFromTx(ShieldedNoteStore& store,
                                      dinero::WalletManager& wallet,
                                      const dinero::Transaction& tx,
                                      std::string* error) {
    if (!tx.IsShielded()) return true;
    sh::ShieldedBundle bundle;
    const auto decode = sh::DeserializeShieldedBundle(tx.shielded_bundle_bytes,
                                                       &bundle);
    if (decode != sh::BundleDecodeError::Ok) {
        if (error) *error = "outgoing_bundle_decode_failed";
        return false;
    }
    ScopedViewingHashes ovks(wallet.GetShieldedOutgoingViewingKeys());
    return PersistOutgoingNotes(store, bundle, ovks.values,
                                wallet.getBlockchainHeight(),
                                tx.GetTxid().AsUint256().GetHex(),
                                /*confirmed=*/false);
}

std::string DeriveShieldedStorePath(const dinero::WalletManager& wallet) {
    const std::string p2mr_path = wallet.GetV7P2MRStorePath();
    if (p2mr_path.empty()) {
        return {};
    }

    // UTF-8 throughout: the path names a wallet (wallet/wallet_paths.h).
    std::filesystem::path path = dinero::wallet::Utf8Path(p2mr_path);
    std::string filename = dinero::wallet::Utf8String(path.filename());
    constexpr const char* kP2MRPrefix = "v7_p2mr_";
    if (filename.rfind(kP2MRPrefix, 0) == 0) {
        filename.replace(0, std::char_traits<char>::length(kP2MRPrefix), "shielded_notes_");
        path.replace_filename(dinero::wallet::Utf8Path(filename));
        return dinero::wallet::Utf8String(path);
    }

    path.replace_filename("shielded_notes.db");
    return dinero::wallet::Utf8String(path);
}

const char* DecodeErrorToString(sh::BundleDecodeError error) {
    switch (error) {
        case sh::BundleDecodeError::Ok: return "ok";
        case sh::BundleDecodeError::Truncated: return "truncated";
        case sh::BundleDecodeError::VarintOverflow: return "varint_overflow";
        case sh::BundleDecodeError::TrailingBytes: return "trailing_bytes";
        case sh::BundleDecodeError::NotCanonical: return "not_canonical";
        case sh::BundleDecodeError::OrderViolation: return "order_violation";
    }
    return "unknown";
}

bool EnsureRuntimeLocked(dinero::WalletManager& wallet, std::string* error) {
    const std::string store_path = DeriveShieldedStorePath(wallet);
    if (store_path.empty()) {
        if (error) *error = "no_active_wallet";
        return false;
    }

    if (g_runtime && g_runtime->store_path == store_path) {
        return true;
    }

    auto fresh = std::make_unique<ShieldedRuntime>();
    auto open = fresh->store.Open(store_path);
    if (open != ShieldedNoteStore::OpenResult::Ok) {
        if (error) *error = "shielded_store_open_failed";
        return false;
    }

    const auto leaves = fresh->store.LoadChainLeaves();
    for (const auto& leaf : leaves) {
        fresh->tree.Append(leaf);
    }

    // Phase 3 wave 3c: roll back any pending-spent rows whose unshield tx
    // never mined (daemon crash, mempool eviction, or restart without
    // mempool persistence). The mempool's nullifier-conflict check is the
    // safety net: if the original tx is still pending, a re-spend attempt
    // is rejected with `Shielded nullifier conflict with mempool transaction`.
    fresh->store.UnmarkAllPendingSpent();

    fresh->store_path = store_path;
    g_runtime = std::move(fresh);
    return true;
}

} // namespace

void ReleaseRuntimeStoreOfWallet(const std::string& wallet_name) {
    std::lock_guard<std::mutex> lock(g_runtime_mutex);
    if (g_runtime &&
        std::filesystem::path(g_runtime->store_path).filename().string() ==
            "shielded_notes_" + wallet_name + ".sqlite") {
        g_runtime.reset();
    }
}

bool EnsureWalletRuntime(dinero::WalletManager& wallet, std::string* error) {
    RuntimeWalletLock lock(wallet);
    return EnsureRuntimeLocked(wallet, error);
}

ShieldResult PrepareShield(ShieldParams params, dinero::WalletManager& wallet) {
    ShieldResult out;

    if (params.value_una == 0) {
        out.status = OpStatus::InvalidParams;
        out.error = "value must be positive";
        return out;
    }

    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        out.status = OpStatus::StoreError;
        out.error = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return out;
    }

    sh::Hash secret_key = RandomHash();
    sh::Hash zero{};
    sh::Hash public_key = sh::PoseidonHash2(secret_key, zero);
    sh::Hash randomness = RandomHash();
    sh::Hash value_hash = ValueToHash(params.value_una);
    // Phase 2 wave 5: diversifier defaults to zeros until the wallet
    // surfaces shielded addresses (Phase 5).
    sh::Hash diversifier{};
    sh::Hash commitment = sh::NoteCommitment(diversifier, public_key, value_hash, randomness);

    sh::OutputWitness ow;
    ow.value = value_hash;
    ow.public_key = public_key;
    ow.randomness = randomness;
    ow.d = diversifier;

    sh::OutputPublicInputs opi;
    opi.commitment = commitment;

    auto proof = sh::ProveOutput(ow, opi, nullptr);
    if (proof.empty()) {
        out.status = OpStatus::ProofError;
        out.error = "output proof generation failed";
        OPENSSL_cleanse(secret_key.data(), secret_key.size());
        return out;
    }

    if (!g_runtime->store.AddPendingNote(params.value_una,
                                         secret_key,
                                         public_key,
                                         randomness,
                                         commitment,
                                         params.current_height)) {
        out.status = OpStatus::StoreError;
        out.error = "failed to persist pending shielded note";
        OPENSSL_cleanse(secret_key.data(), secret_key.size());
        return out;
    }

    out.status = OpStatus::Ok;
    out.commitment = commitment;
    out.nullifier_key = secret_key;
    out.output_proof = std::move(proof);

    OPENSSL_cleanse(secret_key.data(), secret_key.size());
    return out;
}

UnshieldResult UnshieldConfirmed(UnshieldParams params, dinero::WalletManager& wallet) {
    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        UnshieldResult out;
        out.status = OpStatus::StoreError;
        out.error = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return out;
    }
    return Unshield(params, g_runtime->store, g_runtime->tree);
}

bool ProcessConfirmedBlock(dinero::WalletManager& wallet,
                           uint32_t height,
                           const std::vector<dinero::Transaction>& transactions,
                           std::string* error) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, error)) {
        return false;
    }

    // Phase 5 Wave 3e + multi-account: trial-decrypt every shielded
    // output against the wallet's receive/view cache. This deliberately
    // does not require spend unlock; wallet.lock and spend-time timeout
    // only drop spend secrets.
    namespace shdrv = ::dinero::wallet::shielded;
    auto recipient_authorities = GetRecipientScanAuthorities(wallet);
    ScopedViewingHashes wallet_ovks(wallet.GetShieldedOutgoingViewingKeys());

    for (const auto& tx : transactions) {
        if (!tx.IsShielded()) {
            continue;
        }

        sh::ShieldedBundle bundle;
        const auto decode = sh::DeserializeShieldedBundle(tx.shielded_bundle_bytes, &bundle);
        if (decode != sh::BundleDecodeError::Ok) {
            if (error) {
                *error = std::string("shielded_bundle_decode_failed: ") + DecodeErrorToString(decode);
            }
            return false;
        }

        for (const auto& spend : bundle.spends) {
            g_runtime->store.MarkSpentByNullifier(spend.nullifier, height);
        }

        for (const auto& output : bundle.outputs) {
            // Wave 3e + multi-account: addressed-output detection.
            // Trial-decrypt the encrypted_note against every account's
            // ivk; on first AEAD success, sanity-check the recomputed
            // commitment and register the note as pending so the
            // ConfirmNote step below promotes it. Stops at the first
            // matching ivk (a note can only belong to one account).
            if (auto owned = RecognizeOwnedNote(output, recipient_authorities, height)) {
                (void)g_runtime->store.AddPendingNote(
                    owned->plaintext.value_una, owned->secret_key,
                    owned->nullifier_key,
                    owned->public_key, owned->plaintext.rcm,
                    output.commitment, height, owned->key_scheme,
                    owned->d_packed, owned->plaintext.memo);
                OPENSSL_cleanse(owned->secret_key.data(),
                                owned->secret_key.size());
            }

            const uint64_t leaf_index = g_runtime->store.GetChainLeafCount();
            if (!g_runtime->store.AppendChainLeaf(output.commitment, leaf_index, height)) {
                if (error) *error = "shielded_leaf_append_failed";
                return false;
            }

            const uint64_t new_count = g_runtime->store.GetChainLeafCount();
            if (new_count == leaf_index + 1) {
                g_runtime->tree.Append(output.commitment);
                g_runtime->store.ConfirmNote(output.commitment, leaf_index, height);
            } else if (new_count != leaf_index) {
                if (error) *error = "shielded_leaf_count_drift";
                return false;
            }
        }
        if (!PersistOutgoingNotes(g_runtime->store, bundle, wallet_ovks.values, height,
                                  tx.GetTxid().AsUint256().GetHex(),
                                  /*confirmed=*/true)) {
            if (error) *error = "shielded_outgoing_note_persist_failed";
            return false;
        }
    }

    return true;
}

bool RescanConfirmedBlock(dinero::WalletManager& wallet,
                          uint32_t height,
                          const std::vector<dinero::Transaction>& transactions,
                          std::string* error) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, error)) {
        return false;
    }

    bool has_shielded_activity = false;
    bool has_shielded_outputs = false;
    for (const auto& tx : transactions) {
        if (!tx.IsShielded()) {
            continue;
        }
        sh::ShieldedBundle bundle;
        const auto decode = sh::DeserializeShieldedBundle(tx.shielded_bundle_bytes, &bundle);
        if (decode != sh::BundleDecodeError::Ok) {
            if (error) {
                *error = std::string("shielded_bundle_decode_failed: ") + DecodeErrorToString(decode);
            }
            return false;
        }
        has_shielded_activity = true;
        if (!bundle.outputs.empty()) {
            has_shielded_outputs = true;
            break;
        }
    }
    if (!has_shielded_activity) {
        return true;
    }

    namespace shdrv = ::dinero::wallet::shielded;
    std::vector<RecipientScanAuthority> recipient_authorities;
    ScopedViewingHashes wallet_ovks;
    if (has_shielded_outputs) {
        recipient_authorities = GetRecipientScanAuthorities(wallet);
        wallet_ovks.values = wallet.GetShieldedOutgoingViewingKeys();
    }

    if (has_shielded_outputs && recipient_authorities.empty()) {
        if (error) *error = "shielded_rescan_no_viewing_keys_unlock_once";
        return false;
    }

    auto leaves = g_runtime->store.LoadChainLeaves();

    for (const auto& tx : transactions) {
        if (!tx.IsShielded()) {
            continue;
        }

        sh::ShieldedBundle bundle;
        const auto decode = sh::DeserializeShieldedBundle(tx.shielded_bundle_bytes, &bundle);
        if (decode != sh::BundleDecodeError::Ok) {
            if (error) {
                *error = std::string("shielded_bundle_decode_failed: ") + DecodeErrorToString(decode);
            }
            return false;
        }

        for (const auto& spend : bundle.spends) {
            g_runtime->store.MarkSpentByNullifier(spend.nullifier, height);
        }

        for (const auto& output : bundle.outputs) {
            auto leaf_index_opt = FindLeafIndex(leaves, output.commitment);
            uint64_t leaf_index = 0;
            if (leaf_index_opt) {
                leaf_index = *leaf_index_opt;
            } else {
                // Historical restore path: if wallet shielded leaves are not
                // populated yet, append in chain order. Rescans over an
                // already-synced wallet take the branch above and remain
                // idempotent.
                leaf_index = g_runtime->store.GetChainLeafCount();
                if (!g_runtime->store.AppendChainLeaf(output.commitment, leaf_index, height)) {
                    if (error) *error = "shielded_leaf_append_failed";
                    return false;
                }
                g_runtime->tree.Append(output.commitment);
                leaves.push_back(output.commitment);
            }

            if (auto owned = RecognizeOwnedNote(output, recipient_authorities, height)) {
                if (!HasOwnedNoteCommitment(g_runtime->store,
                                            output.commitment) &&
                    !g_runtime->store.AddNote(
                        owned->plaintext.value_una, owned->secret_key,
                        owned->nullifier_key,
                        owned->public_key, owned->plaintext.rcm,
                        output.commitment, leaf_index, height,
                        owned->key_scheme, owned->d_packed, owned->plaintext.memo)) {
                    OPENSSL_cleanse(owned->secret_key.data(),
                                    owned->secret_key.size());
                    if (error) *error = "shielded_rescan_note_insert_failed";
                    return false;
                }
                OPENSSL_cleanse(owned->secret_key.data(),
                                owned->secret_key.size());
            }
        }
        if (!PersistOutgoingNotes(g_runtime->store, bundle, wallet_ovks.values, height,
                                  tx.GetTxid().AsUint256().GetHex(),
                                  /*confirmed=*/true)) {
            if (error) *error = "shielded_rescan_outgoing_note_insert_failed";
            return false;
        }
    }

    return true;
}

bool ProcessDisconnectedBlock(dinero::WalletManager& wallet,
                              uint32_t height,
                              const dinero::Block& block,
                              std::string* error) {
    (void)height;
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, error)) {
        return false;
    }

    uint64_t removed_outputs = 0;
    for (const auto& tx : block.vtx) {
        if (!tx.IsShielded()) {
            continue;
        }

        sh::ShieldedBundle bundle;
        const auto decode = sh::DeserializeShieldedBundle(tx.shielded_bundle_bytes, &bundle);
        if (decode != sh::BundleDecodeError::Ok) {
            if (error) {
                *error = std::string("shielded_bundle_decode_failed: ") + DecodeErrorToString(decode);
            }
            return false;
        }

        for (const auto& spend : bundle.spends) {
            g_runtime->store.UnmarkSpentByNullifier(spend.nullifier);
        }
        for (const auto& output : bundle.outputs) {
            g_runtime->store.UnconfirmNote(output.commitment);
            if (!g_runtime->store.RemoveOutgoingNote(output.commitment)) {
                if (error) *error = "shielded_outgoing_reorg_remove_failed";
                return false;
            }
            ++removed_outputs;
        }
    }

    const uint64_t current_size = g_runtime->store.GetChainLeafCount();
    if (removed_outputs > current_size) {
        if (error) *error = "shielded_tree_underflow";
        return false;
    }

    const uint64_t new_size = current_size - removed_outputs;
    if (!g_runtime->store.TruncateChainLeaves(new_size)) {
        if (error) *error = "shielded_leaf_truncate_failed";
        return false;
    }
    if (!g_runtime->tree.Truncate(new_size)) {
        if (error) *error = "shielded_tree_truncate_failed";
        return false;
    }

    return true;
}

std::vector<ShieldedNote> ListShieldedNotes(dinero::WalletManager& wallet, bool include_pending) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, nullptr)) {
        return {};
    }
    return include_pending ? g_runtime->store.ListAll() : g_runtime->store.ListUnspent();
}

std::vector<OutgoingShieldedNote> ListOutgoingShieldedNotes(
    dinero::WalletManager& wallet) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, nullptr)) return {};
    return g_runtime->store.ListOutgoingNotes();
}

uint64_t GetShieldedBalance(dinero::WalletManager& wallet) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, nullptr)) {
        return 0;
    }
    return g_runtime->store.GetBalance();
}

uint64_t GetShieldedTreeSize(dinero::WalletManager& wallet) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, nullptr)) {
        return 0;
    }
    return g_runtime->tree.Size();
}

bool RollbackPendingTransaction(
    dinero::WalletManager& wallet,
    const std::vector<sh::Hash>& spend_nullifiers,
    const std::vector<sh::Hash>& pending_commitments,
    std::string* error) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, error)) {
        return false;
    }
    if (!g_runtime->store.RollbackPendingTransaction(spend_nullifiers,
                                                     pending_commitments)) {
        if (error) *error = "shielded_pending_rollback_failed";
        return false;
    }
    return true;
}

bool RestorePendingSpentAfterRetirement(dinero::WalletManager& wallet,
                                        std::string* error) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, error)) return false;
    if (g_runtime->store.UnmarkAllPendingSpent() < 0) {
        if (error) *error = "shielded_retirement_pending_restore_failed";
        return false;
    }
    return true;
}

std::optional<ShieldedNote> SelectUnshieldNote(dinero::WalletManager& wallet,
                                               uint64_t min_value_una) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, nullptr)) {
        return std::nullopt;
    }
    auto unspent = g_runtime->store.ListUnspent();
    // Smallest note satisfying min_value_una. Pre-Wave-3d we don't combine
    // notes, so picking the smallest reduces "wasted" value (the user pays
    // fee out of the note, not change).
    std::optional<ShieldedNote> best;
    for (const auto& n : unspent) {
        if (!n.confirmed || n.spent || n.key_scheme == NoteKeyScheme::PrivateCovenant) continue;
        if (n.value_una < min_value_una) continue;
        if (!best || n.value_una < best->value_una) {
            best = n;
        }
    }
    return best;
}

AttachUnshieldResult AttachUnshieldInputBundle(dinero::Transaction& tx,
                                               uint64_t note_leaf_index,
                                               uint64_t fee_una,
                                               dinero::WalletManager& wallet,
                                               bool persist,
                                               std::optional<UnshieldAutoFee> auto_fee) {
    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        AttachUnshieldResult err{};
        err.status = OpStatus::StoreError;
        err.error  = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return err;
    }

    auto note_opt = g_runtime->store.GetByLeafIndex(note_leaf_index);
    if (!note_opt) {
        AttachUnshieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "no note at leaf_index " + std::to_string(note_leaf_index);
        return err;
    }
    auto note = *note_opt;
    if (!note.confirmed) {
        AttachUnshieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "note not confirmed yet";
        return err;
    }
    if (note.spent) {
        AttachUnshieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "note already spent (or pending-spent)";
        return err;
    }
    if (fee_una >= note.value_una) {
        AttachUnshieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "fee must be strictly less than note value";
        return err;
    }
    std::string authority_error;
    if (!HydrateSpendAuthority(wallet, note, authority_error)) {
        AttachUnshieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error = authority_error;
        return err;
    }

    auto auth_path = g_runtime->tree.GetAuthPath(note.leaf_index);
    if (!auth_path) {
        AttachUnshieldResult err{};
        err.status = OpStatus::ProofError;
        err.error  = "failed to build merkle auth path";
        return err;
    }

    UnshieldNoteInput input;
    input.secret_key  = note.secret_key;
    input.nullifier_key = note.nullifier_key;
    input.randomness  = note.randomness;
    input.d           = note.d;
    input.anchor      = g_runtime->tree.Root();
    input.leaf_index  = note.leaf_index;
    input.value_una   = note.value_una;
    input.merkle_path = auth_path->siblings;
    // Carry the note's key convention into the spend so the proof variant
    // matches the commitment. Omitting it would default to legacy and make
    // every auth note silently unspendable.
    input.key_scheme  = note.key_scheme;

    const bool cv_bound = CvBoundForMiningAtTip(wallet.getBlockchainHeight());
    auto built = BuildUnshieldBundleForTx(tx, input, fee_una, cv_bound, auto_fee,
        sh::CompactRulesFor(dinero::Params()).Active(
            static_cast<uint64_t>(wallet.getBlockchainHeight()) + 1));
    if (built.status != OpStatus::Ok) {
        return built;
    }

    // Mark pending-spent (spent=1, spent_height=0). Mempool eviction hook +
    // wallet startup sweep will roll this back if the tx never mines.
    // Skipped in dry-run mode (persist=false): issue #273 fee measurement
    // discards this tx, so no wallet state may change.
    if (persist &&
        !g_runtime->store.MarkSpentByNullifier(built.nullifier,
                                               /*spent_height=*/0)) {
        AttachUnshieldResult err{};
        err.status = OpStatus::StoreError;
        err.error  = "failed to mark note pending-spent";
        return err;
    }

    return built;
}

AttachShieldResult AttachShieldOutputBundle(dinero::Transaction& tx,
                                            uint64_t value_una,
                                            dinero::WalletManager& wallet,
                                            uint32_t current_height,
                                            bool persist) {
    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        AttachShieldResult err{};
        err.status = OpStatus::StoreError;
        err.error  = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return err;
    }

    // Pure builder does all the cryptographic work + bundle attachment.
    const bool cv_bound = CvBoundForMiningAtTip(wallet.getBlockchainHeight());
    const bool spend_auth = SpendAuthForMiningAtTip(wallet.getBlockchainHeight());
    std::optional<OwnedAddressedRecipient> owned;
    AttachShieldResult built;
    std::string outgoing_error;
    auto outgoing = OutgoingContextForCurrentTip(wallet, outgoing_error);
    if (!outgoing_error.empty()) {
        built.status = OpStatus::InvalidParams;
        built.error = outgoing_error;
        return built;
    }
    if (spend_auth) {
        std::string derive_error;
        owned = DeriveFreshOwnedRecipient(wallet, value_una, derive_error);
        if (!owned) {
            built.status = OpStatus::InvalidParams;
            built.error = derive_error;
            return built;
        }
        built = BuildAddressedShieldBundleForTx(
            tx, owned->recipient, nullptr, cv_bound, true,
            outgoing ? &*outgoing : nullptr,
            sh::CompactRulesFor(dinero::Params()).Active(
                static_cast<uint64_t>(wallet.getBlockchainHeight()) + 1));
        if (built.status == OpStatus::Ok) {
            built.spend_secret_key = owned->spend_secret;
            built.nullifier_key = owned->nullifier_key;
            built.public_key = sh::AuthRecipientCommitmentKey(
                owned->recipient.pk_d_spend,
                owned->recipient.nfk_commitment);
        }
    } else {
        built = BuildShieldBundleForTx(tx, value_una, cv_bound,
            sh::CompactRulesFor(dinero::Params()).Active(
                static_cast<uint64_t>(wallet.getBlockchainHeight()) + 1));
    }
    if (built.status != OpStatus::Ok) {
        return built;
    }

    // Dry-run mode (issue #273 fee measurement): build/attach only, the
    // tx is discarded — do not persist the pending note.
    if (!persist) {
        OPENSSL_cleanse(built.spend_secret_key.data(), built.spend_secret_key.size());
        OPENSSL_cleanse(built.nullifier_key.data(), built.nullifier_key.size());
        return built;
    }

    // Persist the pending note. ProcessConfirmedBlock promotes it to
    // confirmed (and assigns its real leaf_index) once the block lands.
    if (!g_runtime->store.AddPendingNote(value_una,
                                         built.spend_secret_key,
                                         built.nullifier_key,
                                         built.public_key,
                                         built.randomness,
                                         built.commitment,
                                         current_height,
                                         spend_auth ? NoteKeyScheme::Auth
                                                    : NoteKeyScheme::LegacySenderKey,
                                         owned ? owned->d_packed : sh::Hash{})) {
        AttachShieldResult err{};
        err.status = OpStatus::StoreError;
        err.error  = "failed to persist pending shielded note";
        OPENSSL_cleanse(built.spend_secret_key.data(), built.spend_secret_key.size());
        OPENSSL_cleanse(built.nullifier_key.data(), built.nullifier_key.size());
        return err;
    }

    std::string provisional_error;
    if (!PersistProvisionalOutgoingFromTx(g_runtime->store, wallet, tx,
                                           &provisional_error)) {
        (void)g_runtime->store.RollbackPendingTransaction({},
                                                          {built.commitment});
        AttachShieldResult err{};
        err.status = OpStatus::StoreError;
        err.error = provisional_error.empty()
            ? "failed_to_persist_provisional_outgoing_note"
            : provisional_error;
        OPENSSL_cleanse(built.spend_secret_key.data(), built.spend_secret_key.size());
        OPENSSL_cleanse(built.nullifier_key.data(), built.nullifier_key.size());
        return err;
    }

    OPENSSL_cleanse(built.spend_secret_key.data(), built.spend_secret_key.size());
    OPENSSL_cleanse(built.nullifier_key.data(), built.nullifier_key.size());
    return built;
}

// ── Shield-to-recipient: transparent → external dins1 ─────────────────

AttachShieldResult AttachAddressedShieldOutputBundle(
    dinero::Transaction& tx,
    const std::string& recipient_address,
    uint64_t value_una,
    dinero::WalletManager& wallet,
    const std::array<uint8_t, 512>* recipient_memo,
    bool persist, const std::array<uint8_t,512>* covenant_memo) {
    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        AttachShieldResult err{};
        err.status = OpStatus::StoreError;
        err.error  = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return err;
    }

    if (value_una == 0) {
        AttachShieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "value must be positive";
        return err;
    }

    // Decode + network-match BEFORE any tx work (spec §7.1).
    namespace shdrv = ::dinero::wallet::shielded;
    shdrv::DecodedShieldedAddress decoded;
    try {
        decoded = shdrv::DecodeShieldedAddress(recipient_address);
    } catch (const std::exception& e) {
        AttachShieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = std::string("invalid_shielded_address: ") + e.what();
        return err;
    }
    const std::string expected_hrp = ExpectedShieldedHrp();
    if (decoded.hrp != expected_hrp) {
        AttachShieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "invalid_shielded_address: wrong network hrp '" +
                     decoded.hrp + "' (expected '" + expected_hrp + "')";
        return err;
    }

    AddressedRecipient recipient;
    recipient.d         = decoded.d;
    recipient.pk_d      = decoded.pk_d;
    recipient.pk_d_spend = decoded.pk_d_spend;
    recipient.nfk_commitment = decoded.nfk_commitment;
    recipient.value_una = value_una;
    if (covenant_memo) {
        const auto height = dinero::Params().shielded_private_covenant_activation_height;
        if (height == UINT32_MAX || wallet.getBlockchainHeight() < height) {
            AttachShieldResult err{}; err.status = OpStatus::InvalidParams;
            err.error = "private_covenants_not_active"; return err;
        }
        recipient.covenant_memo = *covenant_memo;
    }

    const bool cv_bound = CvBoundForMiningAtTip(wallet.getBlockchainHeight());
    const bool spend_auth = SpendAuthForMiningAtTip(wallet.getBlockchainHeight());
    std::string outgoing_error;
    auto outgoing = OutgoingContextForCurrentTip(wallet, outgoing_error);
    if (!outgoing_error.empty()) {
        AttachShieldResult err{};
        err.status = OpStatus::InvalidParams;
        err.error = outgoing_error;
        return err;
    }
    auto built = BuildAddressedShieldBundleForTx(tx, recipient, recipient_memo,
                                                 cv_bound, spend_auth,
                                                 outgoing ? &*outgoing : nullptr,
            sh::CompactRulesFor(dinero::Params()).Active(
                static_cast<uint64_t>(wallet.getBlockchainHeight()) + 1));
    // No self note to persist — the note belongs to the recipient. `persist`
    // exists only for API symmetry with AttachShieldOutputBundle (dry-run
    // fee measurement); there is no wallet state to mutate here.
    if (built.status == OpStatus::Ok && persist) {
        std::string provisional_error;
        if (!PersistProvisionalOutgoingFromTx(g_runtime->store, wallet, tx,
                                               &provisional_error)) {
            (void)g_runtime->store.RollbackPendingTransaction({},
                                                              {built.commitment});
            AttachShieldResult err{};
            err.status = OpStatus::StoreError;
            err.error = provisional_error.empty()
                ? "failed_to_persist_provisional_outgoing_note"
                : provisional_error;
            return err;
        }
    }
    return built;
}

// ── Phase 3 wave 3d: shielded→shielded self-transfer ─────────────────

std::optional<ShieldedNote> SelectTransferNote(dinero::WalletManager& wallet,
                                               uint64_t min_value_una) {
    return SelectUnshieldNote(wallet, min_value_una);
}

AttachTransferResult AttachTransferInputBundle(dinero::Transaction& tx,
                                               uint64_t note_leaf_index,
                                               uint64_t fee_una,
                                               dinero::WalletManager& wallet,
                                               bool persist) {
    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        AttachTransferResult err{};
        err.status = OpStatus::StoreError;
        err.error  = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return err;
    }

    auto note_opt = g_runtime->store.GetByLeafIndex(note_leaf_index);
    if (!note_opt) {
        AttachTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "no note at leaf_index " + std::to_string(note_leaf_index);
        return err;
    }
    auto note = *note_opt;
    if (!note.confirmed) {
        AttachTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "note not confirmed yet";
        return err;
    }
    if (note.spent) {
        AttachTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "note already spent (or pending-spent)";
        return err;
    }
    if (fee_una >= note.value_una) {
        AttachTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "fee must be strictly less than note value";
        return err;
    }
    std::string authority_error;
    if (!HydrateSpendAuthority(wallet, note, authority_error)) {
        AttachTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error = authority_error;
        return err;
    }

    auto auth_path = g_runtime->tree.GetAuthPath(note.leaf_index);
    if (!auth_path) {
        AttachTransferResult err{};
        err.status = OpStatus::ProofError;
        err.error  = "failed to build merkle auth path";
        return err;
    }

    UnshieldNoteInput input;
    input.secret_key  = note.secret_key;
    input.nullifier_key = note.nullifier_key;
    input.randomness  = note.randomness;
    input.d           = note.d;
    input.anchor      = g_runtime->tree.Root();
    input.leaf_index  = note.leaf_index;
    input.value_una   = note.value_una;
    input.merkle_path = auth_path->siblings;
    // Carry the note's key convention into the spend so the proof variant
    // matches the commitment. Omitting it would default to legacy and make
    // every auth note silently unspendable.
    input.key_scheme  = note.key_scheme;

    const bool cv_bound = CvBoundForMiningAtTip(wallet.getBlockchainHeight());
    auto built = BuildTransferBundleForTx(tx, input, fee_una, cv_bound,
        sh::CompactRulesFor(dinero::Params()).Active(
            static_cast<uint64_t>(wallet.getBlockchainHeight()) + 1));
    if (built.status != OpStatus::Ok) {
        return built;
    }

    // Dry-run mode (issue #273 fee measurement): build/attach only, the
    // tx is discarded — no pending-spent mark, no pending note.
    if (!persist) {
        OPENSSL_cleanse(built.out_secret_key.data(), built.out_secret_key.size());
        return built;
    }

    // Mark the spent note pending-spent so the selector won't pick it again.
    if (!g_runtime->store.MarkSpentByNullifier(built.spend_nullifier,
                                               /*spent_height=*/0)) {
        AttachTransferResult err{};
        err.status = OpStatus::StoreError;
        err.error  = "failed to mark spend note pending-spent";
        OPENSSL_cleanse(built.out_secret_key.data(), built.out_secret_key.size());
        return err;
    }

    // Persist the freshly-created self-output as a pending note. Confirmed +
    // assigned a real leaf_index by ProcessConfirmedBlock once the tx mines.
    const uint32_t created_height = 0;  // pending; promoted at confirm time
    if (!g_runtime->store.AddPendingNote(built.out_value_una,
                                         built.out_secret_key,
                                         built.out_public_key,
                                         built.out_randomness,
                                         built.out_commitment,
                                         created_height)) {
        (void)g_runtime->store.RollbackPendingTransaction(
            {built.spend_nullifier}, {built.out_commitment});
        AttachTransferResult err{};
        err.status = OpStatus::StoreError;
        err.error  = "failed to persist pending transfer-output note";
        OPENSSL_cleanse(built.out_secret_key.data(), built.out_secret_key.size());
        return err;
    }

    OPENSSL_cleanse(built.out_secret_key.data(), built.out_secret_key.size());
    return built;
}

// ── Phase 3 wave 3e: multi-spend + change-output self-transfer ───────

std::optional<std::vector<ShieldedNote>> SelectTransferNotesForValue(
    dinero::WalletManager& wallet,
    uint64_t target_value_una) {
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, nullptr)) {
        return std::nullopt;
    }
    auto unspent = g_runtime->store.ListUnspent();
    // Sort confirmed unspent ascending by value, greedy-fill until target met.
    std::vector<ShieldedNote> candidates;
    for (const auto& n : unspent) {
        if (!n.confirmed || n.spent || n.key_scheme == NoteKeyScheme::PrivateCovenant) continue;
        candidates.push_back(n);
    }
    const bool auth_resources = SpendAuthForMiningAtTip(wallet.getBlockchainHeight());
    std::sort(candidates.begin(), candidates.end(),
              [auth_resources](const ShieldedNote& a, const ShieldedNote& b) {
                  // Auth has a four-input bound. Largest first finds a valid
                  // subset whenever any subset within that bound can fund it.
                  if (a.value_una == b.value_una) return a.leaf_index < b.leaf_index;
                  return auth_resources ? a.value_una > b.value_una : a.value_una < b.value_una;
              });
    std::vector<ShieldedNote> picked;
    uint64_t cum = 0;
    for (const auto& n : candidates) {
        if (auth_resources && picked.size() == sh::kAuthMaxSpends) break;
        picked.push_back(n);
        cum += n.value_una;
        if (cum >= target_value_una) {
            return picked;
        }
    }
    return std::nullopt;  // insufficient
}

AttachMultiTransferResult AttachMultiTransferInputBundle(
    dinero::Transaction& tx,
    const std::vector<uint64_t>& note_leaf_indices,
    const std::vector<uint64_t>& output_values,
    uint64_t fee_una,
    dinero::WalletManager& wallet,
    bool persist) {
    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        AttachMultiTransferResult err{};
        err.status = OpStatus::StoreError;
        err.error  = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return err;
    }

    if (note_leaf_indices.empty()) {
        AttachMultiTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "at least one note leaf_index required";
        return err;
    }

    // Resolve every leaf index against the store + tree, build the
    // UnshieldNoteInput vector. Anchor is the wallet-tree root at
    // selection time (single root for the whole bundle).
    const auto root = g_runtime->tree.Root();
    std::vector<UnshieldNoteInput> spends;
    spends.reserve(note_leaf_indices.size());
    for (uint64_t leaf_index : note_leaf_indices) {
        auto note_opt = g_runtime->store.GetByLeafIndex(leaf_index);
        if (!note_opt) {
            AttachMultiTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error  = "no note at leaf_index " + std::to_string(leaf_index);
            return err;
        }
        auto note = *note_opt;
        if (!note.confirmed) {
            AttachMultiTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error  = "note " + std::to_string(leaf_index) + " not confirmed";
            return err;
        }
        if (note.spent) {
            AttachMultiTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error  = "note " + std::to_string(leaf_index) + " already spent (or pending-spent)";
            return err;
        }
        std::string authority_error;
        if (!HydrateSpendAuthority(wallet, note, authority_error)) {
            AttachMultiTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error = "note " + std::to_string(leaf_index) + ": " +
                        authority_error;
            return err;
        }
        auto auth_path = g_runtime->tree.GetAuthPath(note.leaf_index);
        if (!auth_path) {
            AttachMultiTransferResult err{};
            err.status = OpStatus::ProofError;
            err.error  = "failed to build merkle auth path for leaf " +
                         std::to_string(leaf_index);
            return err;
        }
        UnshieldNoteInput input;
        input.secret_key  = note.secret_key;
        input.nullifier_key = note.nullifier_key;
        input.randomness  = note.randomness;
        input.d           = note.d;
        input.anchor      = root;
        input.leaf_index  = note.leaf_index;
        input.value_una   = note.value_una;
        input.merkle_path = auth_path->siblings;
        input.key_scheme  = note.key_scheme;
        spends.push_back(std::move(input));
    }

    const bool cv_bound = CvBoundForMiningAtTip(wallet.getBlockchainHeight());
    auto built = BuildMultiTransferBundleForTx(tx, spends, output_values, fee_una, cv_bound,
        sh::CompactRulesFor(dinero::Params()).Active(
            static_cast<uint64_t>(wallet.getBlockchainHeight()) + 1));
    if (built.status != OpStatus::Ok) {
        return built;
    }

    // Dry-run mode (issue #273 fee measurement): build/attach only, the
    // tx is discarded — no pending-spent marks, no pending notes.
    if (!persist) {
        for (auto& m : built.outputs) {
            OPENSSL_cleanse(m.secret_key.data(), m.secret_key.size());
        }
        return built;
    }

    // Mark every spent note pending-spent.
    for (const auto& nullifier : built.spend_nullifiers) {
        if (!g_runtime->store.MarkSpentByNullifier(nullifier, /*spent_height=*/0)) {
            std::vector<sh::Hash> commitments;
            commitments.reserve(built.outputs.size());
            for (const auto& output : built.outputs) {
                commitments.push_back(output.commitment);
            }
            (void)g_runtime->store.RollbackPendingTransaction(
                built.spend_nullifiers, commitments);
            AttachMultiTransferResult err{};
            err.status = OpStatus::StoreError;
            err.error  = "failed to mark spend note pending-spent";
            for (auto& m : built.outputs) {
                OPENSSL_cleanse(m.secret_key.data(), m.secret_key.size());
            }
            return err;
        }
    }

    // Persist every fresh self-output as a pending note.
    const uint32_t created_height = 0;
    for (const auto& mat : built.outputs) {
        if (!g_runtime->store.AddPendingNote(mat.value_una,
                                             mat.secret_key,
                                             mat.public_key,
                                             mat.randomness,
                                             mat.commitment,
                                             created_height)) {
            std::vector<sh::Hash> commitments;
            commitments.reserve(built.outputs.size());
            for (const auto& output : built.outputs) {
                commitments.push_back(output.commitment);
            }
            (void)g_runtime->store.RollbackPendingTransaction(
                built.spend_nullifiers, commitments);
            AttachMultiTransferResult err{};
            err.status = OpStatus::StoreError;
            err.error  = "failed to persist pending transfer-output note";
            for (auto& m : built.outputs) {
                OPENSSL_cleanse(m.secret_key.data(), m.secret_key.size());
            }
            return err;
        }
    }

    for (auto& m : built.outputs) {
        OPENSSL_cleanse(m.secret_key.data(), m.secret_key.size());
    }
    return built;
}

// ── Phase 5 Wave 3d: addressed transfer wrapper ──────────────────────

AttachAddressedTransferResult AttachAddressedTransferInputBundle(
    dinero::Transaction& tx,
    const std::vector<uint64_t>& note_leaf_indices,
    const std::string& recipient_address,
    uint64_t recipient_value_una,
    uint64_t fee_una,
    dinero::WalletManager& wallet,
    const std::string* recipient_memo_utf8,
    bool persist, const std::array<uint8_t,512>* covenant_memo) {
    RuntimeWalletLock lock(wallet);
    std::string init_error;
    if (!EnsureRuntimeLocked(wallet, &init_error)) {
        AttachAddressedTransferResult err{};
        err.status = OpStatus::StoreError;
        err.error  = init_error.empty() ? "shielded_store_init_failed" : init_error;
        return err;
    }

    if (note_leaf_indices.empty() || recipient_value_una == 0 || fee_una == 0) {
        AttachAddressedTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "addressed transfer requires >=1 spend, positive recipient & fee";
        return err;
    }

    // Decode recipient address.
    namespace shdrv = ::dinero::wallet::shielded;
    shdrv::DecodedShieldedAddress recipient_decoded;
    try {
        recipient_decoded = shdrv::DecodeShieldedAddress(recipient_address);
    } catch (const std::exception& e) {
        AttachAddressedTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = std::string("decode_recipient_address: ") + e.what();
        return err;
    }

    // Resolve every leaf-index → UnshieldNoteInput against current tree.
    const auto root = g_runtime->tree.Root();
    std::vector<UnshieldNoteInput> spends;
    spends.reserve(note_leaf_indices.size());
    uint64_t spend_sum = 0;
    for (uint64_t leaf_index : note_leaf_indices) {
        auto note_opt = g_runtime->store.GetByLeafIndex(leaf_index);
        if (!note_opt) {
            AttachAddressedTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error  = "no note at leaf_index " + std::to_string(leaf_index);
            return err;
        }
        auto note = *note_opt;
        if (!note.confirmed) {
            AttachAddressedTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error  = "note " + std::to_string(leaf_index) + " not confirmed";
            return err;
        }
        if (note.spent) {
            AttachAddressedTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error  = "note " + std::to_string(leaf_index) + " already spent";
            return err;
        }
        std::string authority_error;
        if (!HydrateSpendAuthority(wallet, note, authority_error)) {
            AttachAddressedTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error = "note " + std::to_string(leaf_index) + ": " +
                        authority_error;
            return err;
        }
        auto auth_path = g_runtime->tree.GetAuthPath(note.leaf_index);
        if (!auth_path) {
            AttachAddressedTransferResult err{};
            err.status = OpStatus::ProofError;
            err.error  = "merkle auth path failed for leaf " + std::to_string(leaf_index);
            return err;
        }
        UnshieldNoteInput input;
        input.secret_key  = note.secret_key;
        input.nullifier_key = note.nullifier_key;
        input.randomness  = note.randomness;
        input.d           = note.d;
        input.anchor      = root;
        input.leaf_index  = note.leaf_index;
        input.value_una   = note.value_una;
        input.merkle_path = auth_path->siblings;
        input.key_scheme  = note.key_scheme;
        spend_sum += note.value_una;
        spends.push_back(std::move(input));
    }
    if (spend_sum < recipient_value_una + fee_una) {
        AttachAddressedTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error  = "insufficient: sum(spend) < amount + fee";
        return err;
    }
    const uint64_t change_value = spend_sum - recipient_value_una - fee_una;

    AddressedRecipient recipient;
    recipient.d         = recipient_decoded.d;
    recipient.pk_d      = recipient_decoded.pk_d;
    recipient.pk_d_spend = recipient_decoded.pk_d_spend;
    recipient.nfk_commitment = recipient_decoded.nfk_commitment;
    recipient.value_una = recipient_value_una;
    if (covenant_memo) {
        const auto h = dinero::Params().shielded_private_covenant_activation_height;
        if (h == UINT32_MAX || wallet.getBlockchainHeight() < h) {
            AttachAddressedTransferResult err{}; err.error = "private_covenants_not_active"; return err;
        }
        recipient.covenant_memo = *covenant_memo;
    }

    std::array<uint8_t, 512> memo_buf{};
    bool have_memo = false;
    if (recipient_memo_utf8 != nullptr && !recipient_memo_utf8->empty()) {
        const std::size_t copy_len =
            std::min<std::size_t>(recipient_memo_utf8->size(), memo_buf.size());
        std::memcpy(memo_buf.data(), recipient_memo_utf8->data(), copy_len);
        have_memo = true;
    }
    const bool cv_bound = CvBoundForMiningAtTip(wallet.getBlockchainHeight());
    const bool spend_auth = SpendAuthForMiningAtTip(wallet.getBlockchainHeight());
    std::string outgoing_error;
    auto outgoing = OutgoingContextForCurrentTip(wallet, outgoing_error);
    if (!outgoing_error.empty()) {
        AttachAddressedTransferResult err{};
        err.status = OpStatus::InvalidParams;
        err.error = outgoing_error;
        return err;
    }
    std::optional<OwnedAddressedRecipient> owned_change;
    if (spend_auth && change_value > 0) {
        std::string derive_error;
        owned_change = DeriveFreshOwnedRecipient(wallet, change_value, derive_error);
        if (!owned_change) {
            AttachAddressedTransferResult err{};
            err.status = OpStatus::InvalidParams;
            err.error = derive_error;
            return err;
        }
    }
    auto built = BuildAddressedTransferBundleForTx(
        tx, spends, recipient, change_value, fee_una,
        have_memo ? &memo_buf : nullptr, cv_bound, spend_auth,
        owned_change ? &owned_change->recipient : nullptr,
        outgoing ? &*outgoing : nullptr,
        sh::CompactRulesFor(dinero::Params()).Active(
            static_cast<uint64_t>(wallet.getBlockchainHeight()) + 1));
    if (built.status != OpStatus::Ok) {
        return built;
    }
    if (owned_change) {
        built.change_secret_key = owned_change->spend_secret;
        built.change_nullifier_key = owned_change->nullifier_key;
    }

    // Dry-run mode (issue #273 fee measurement): build/attach only, the
    // tx is discarded — no pending-spent marks, no pending change note.
    if (!persist) {
        OPENSSL_cleanse(built.change_secret_key.data(),
                        built.change_secret_key.size());
        OPENSSL_cleanse(built.change_nullifier_key.data(),
                        built.change_nullifier_key.size());
        return built;
    }

    // Mark spent notes pending-spent.
    for (const auto& nullifier : built.spend_nullifiers) {
        if (!g_runtime->store.MarkSpentByNullifier(nullifier, /*spent_height=*/0)) {
            const std::vector<sh::Hash> commitments = built.had_change
                ? std::vector<sh::Hash>{built.change_commitment}
                : std::vector<sh::Hash>{};
            (void)g_runtime->store.RollbackPendingTransaction(
                built.spend_nullifiers, commitments);
            AttachAddressedTransferResult err{};
            err.status = OpStatus::StoreError;
            err.error  = "failed to mark spend note pending-spent";
            OPENSSL_cleanse(built.change_secret_key.data(),
                            built.change_secret_key.size());
            OPENSSL_cleanse(built.change_nullifier_key.data(),
                            built.change_nullifier_key.size());
            return err;
        }
    }

    // Persist legacy-style change note (if any) so wallet keeps seeing it.
    if (built.had_change) {
        const uint32_t created_height = 0;  // pending; promoted at confirm
        if (!g_runtime->store.AddPendingNote(built.change_value_una,
                                             built.change_secret_key,
                                             built.change_nullifier_key,
                                             built.change_public_key,
                                             built.change_randomness,
                                             built.change_commitment,
                                             created_height,
                                             built.change_key_scheme,
                                             built.change_d)) {
            (void)g_runtime->store.RollbackPendingTransaction(
                built.spend_nullifiers, {built.change_commitment});
            AttachAddressedTransferResult err{};
            err.status = OpStatus::StoreError;
            err.error  = "failed to persist pending change note";
            OPENSSL_cleanse(built.change_secret_key.data(),
                            built.change_secret_key.size());
            OPENSSL_cleanse(built.change_nullifier_key.data(),
                            built.change_nullifier_key.size());
            return err;
        }
    }

    std::string provisional_error;
    if (!PersistProvisionalOutgoingFromTx(g_runtime->store, wallet, tx,
                                           &provisional_error)) {
        std::vector<sh::Hash> commitments{built.recipient_commitment};
        if (built.had_change) commitments.push_back(built.change_commitment);
        (void)g_runtime->store.RollbackPendingTransaction(
            built.spend_nullifiers, commitments);
        AttachAddressedTransferResult err{};
        err.status = OpStatus::StoreError;
        err.error = provisional_error.empty()
            ? "failed_to_persist_provisional_outgoing_note"
            : provisional_error;
        OPENSSL_cleanse(built.change_secret_key.data(),
                        built.change_secret_key.size());
        OPENSSL_cleanse(built.change_nullifier_key.data(),
                        built.change_nullifier_key.size());
        return err;
    }

    OPENSSL_cleanse(built.change_secret_key.data(), built.change_secret_key.size());
    OPENSSL_cleanse(built.change_nullifier_key.data(),
                    built.change_nullifier_key.size());
    return built;
}

AttachUnshieldResult AttachPrivateCovenantInputBundle(dinero::Transaction& tx,
    uint64_t leaf_index, const sh::Hash& expected_commitment, dinero::WalletManager& wallet, bool persist) {
    AttachUnshieldResult result{};
    RuntimeWalletLock lock(wallet);
    if (!EnsureRuntimeLocked(wallet, &result.error)) return result;
    const auto activation = dinero::Params().shielded_private_covenant_activation_height;
    const auto height = wallet.getBlockchainHeight();
    if (activation == UINT32_MAX || height < activation) {
        result.error = "private_covenants_not_active"; return result;
    }
    auto stored = g_runtime->store.GetByLeafIndex(leaf_index);
    if (!stored || !stored->confirmed || stored->spent || stored->key_scheme != NoteKeyScheme::PrivateCovenant) {
        result.error = "confirmed_private_covenant_required"; return result;
    }
    if (stored->commitment != expected_commitment) {
        result.error = "private_covenant_commitment_changed"; return result;
    }
    auto& note = *stored;
    const auto descriptor = DecodePrivateCovenantDescriptor(note.covenant_memo);
    if (!descriptor || PrivateCovenantFundingValue(*descriptor) != note.value_una || height < descriptor->minimum_height) {
        result.error = "private_covenant_locked_or_invalid"; return result;
    }
    if (!tx.vin.empty() || !tx.vout.empty() || tx.version != dinero::Transaction::TX_VERSION_SHIELDED_V2) {
        result.error = "private_covenant_requires_private_v6_envelope"; return result;
    }
    if (!HydrateSpendAuthority(wallet, note, result.error)) return result;
    struct EraseSecret { sh::Hash& value; ~EraseSecret(){ OPENSSL_cleanse(value.data(),value.size()); } } erase{note.secret_key};
    const auto path = g_runtime->tree.GetAuthPath(leaf_index);
    if (!path) { result.error = "private_covenant_path_unavailable"; return result; }
    std::vector<sh::PlannedOutput> outputs;
    for (const auto& material : DerivePrivateCovenantOutputs(*descriptor)) {
        AddressedRecipient recipient;
        recipient.d = material.recipient.d; recipient.pk_d = material.recipient.pk_d;
        recipient.pk_d_spend = material.recipient.pk_d_spend; recipient.nfk_commitment = material.recipient.nfk_commitment;
        recipient.value_una = material.value_una;
        auto built = BuildAddressedRecipientOutput(recipient, nullptr, true, true, &material.rcm, &material.esk);
        if (built.status != OpStatus::Ok || built.commitment != material.output.commitment ||
            built.planned.encrypted_note != material.output.encrypted_note) {
            result.error = "private_covenant_output_reconstruction_failed"; return result;
        }
        outputs.push_back(std::move(built.planned));
    }
    sh::SpendWitness witness{};
    witness.secret_key = note.secret_key; witness.nullifier_key = note.nullifier_key;
    witness.leaf_index = leaf_index; witness.value = ValueToHash(note.value_una);
    witness.randomness = note.randomness; witness.d = note.d;
    witness.rcv = RandomHash(); witness.merkle_path = path->siblings;
    EraseSecret erase_witness{witness.secret_key};
    sh::SpendPublicInputs inputs{};
    inputs.anchor = g_runtime->tree.Root(); inputs.nullifier = sh::ComputeNullifier(note.nullifier_key, leaf_index);
    inputs.covenant_outputs = PrivateCovenantDescriptorRoot(*descriptor);
    inputs.covenant_minimum_height = descriptor->minimum_height;
    if (sh::PedersenCommit(witness.rcv, note.value_una, inputs.cv) != sh::PedersenResult::Ok) {
        result.error = "private_covenant_cv_failed"; return result;
    }
    auto proof = sh::ProveSpend(witness, inputs, nullptr, true, true, true, true);
    if (proof.empty()) { result.error = "private_covenant_proof_failed"; return result; }
    sh::PlannedSpend spend{inputs.nullifier,inputs.anchor,note.value_una,witness.rcv,std::move(proof),RandomHash()};
    tx.SetExplicitFee(descriptor->fee_una);
    sh::ShieldedBundle bundle;
    if (sh::BuildShieldedBundle({spend}, outputs, sh::ComputeShieldedTxSighash(tx), bundle) != sh::BundleBuildResult::Ok) {
        result.error = "private_covenant_bundle_failed"; return result;
    }
    tx.shielded_bundle_bytes = sh::SerializeShieldedBundle(bundle);
    if (!sh::CheckTxResourceEnvelope(tx,true,result.error)) { tx.shielded_bundle_bytes.clear(); return result; }
    if (persist && !g_runtime->store.MarkSpentByNullifier(inputs.nullifier,0)) {
        result.error = "private_covenant_pending_spend_failed"; return result;
    }
    result.nullifier = inputs.nullifier; result.bundle_bytes = tx.shielded_bundle_bytes.size();
    result.status = OpStatus::Ok; return result;
}

} // namespace dinero::wallet::shielded_ops
