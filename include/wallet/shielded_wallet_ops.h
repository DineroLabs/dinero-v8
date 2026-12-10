#pragma once
/**
 * Shielded wallet operations — shield, unshield, private balance.
 *
 * These are pure handler functions (no JSON, no RPC server dependency).
 * The JSON-RPC adapter layer calls these with parsed params.
 */

#include "consensus/shielded/bundle_builder.h"
#include "consensus/shielded/commitment_tree.h"
#include "consensus/shielded/shielded_circuit.h"
#include "primitives/block.h"
#include "wallet/transaction.h"
#include "wallet/shielded_note_store.h"
#include "wallet/shielded_outgoing_view.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dinero {
class WalletManager;
}

namespace dinero::wallet::shielded_ops {

enum class OpStatus : uint8_t {
    Ok              = 0,
    InvalidParams   = 1,
    InsufficientFunds = 2,
    StoreError      = 3,
    ProofError      = 4,
    InternalError   = 5,
};

// ── Shield: transparent → private ────────────────────────────────────

struct ShieldParams {
    uint64_t value_una;         ///< amount to shield
    uint32_t current_height;
};

struct ShieldResult {
    OpStatus status = OpStatus::InternalError;
    consensus::shielded::Hash commitment{};
    consensus::shielded::Hash nullifier_key{};  ///< secret_key for this note
    uint64_t leaf_index = 0;
    std::vector<uint8_t> output_proof;
    std::string error;
};

/**
 * Create a shielded note from transparent value.
 *
 * This does NOT create or sign the transparent transaction. It:
 *   1. Generates a fresh secret_key (random)
 *   2. Derives public_key = Poseidon(secret_key, 0)
 *   3. Generates random note randomness
 *   4. Computes commitment = NoteCommitment(value, pk, randomness)
 *   5. Generates output proof
 *   6. Stores the note in the ShieldedNoteStore
 *
 * The caller is responsible for building a v5 transaction that:
 *   - Spends transparent UTXOs totaling value_una + fee
 *   - Carries a ShieldedBundle with this commitment + proof
 */
ShieldResult Shield(ShieldParams params,
                    ShieldedNoteStore& store,
                    consensus::shielded::CommitmentTree& tree);

// ── Unshield: private → transparent ──────────────────────────────────

struct UnshieldParams {
    uint64_t leaf_index;        ///< which note to spend
    uint32_t current_height;
};

struct UnshieldResult {
    OpStatus status = OpStatus::InternalError;
    consensus::shielded::Hash nullifier{};
    consensus::shielded::Hash anchor{};
    uint64_t value_una = 0;
    std::vector<uint8_t> spend_proof;
    std::string error;
};

/**
 * Spend a shielded note, producing a nullifier + spend proof.
 *
 * The caller builds a v5 transaction that:
 *   - Carries a ShieldedBundle with this nullifier + proof
 *   - Has a transparent output for value_una - fee
 */
UnshieldResult Unshield(UnshieldParams params,
                        ShieldedNoteStore& store,
                        const consensus::shielded::CommitmentTree& tree);

// ── Wallet runtime-backed helpers ────────────────────────────────────

/**
 * Ensure the wallet-scoped shielded runtime is open and its tree rebuilt
 * from persisted shielded chain leaves.
 */
bool EnsureWalletRuntime(dinero::WalletManager& wallet, std::string* error = nullptr);

/**
 * Close the cached shielded note store if it belongs to the named wallet, so
 * nothing keeps using it under that name (call before that wallet's files
 * are renamed). The store is reopened from disk the next time the wallet is
 * active.
 */
void ReleaseRuntimeStoreOfWallet(const std::string& wallet_name);

/**
 * Prepare a new local shielded note without guessing its eventual
 * on-chain leaf index. The note remains pending until block sync
 * confirms its commitment in the shielded output stream.
 */
ShieldResult PrepareShield(ShieldParams params, dinero::WalletManager& wallet);

/**
 * Spend a confirmed shielded note using the wallet-maintained shielded
 * commitment tree built from connected blocks.
 */
UnshieldResult UnshieldConfirmed(UnshieldParams params, dinero::WalletManager& wallet);

/**
 * Feed a newly connected block into the wallet-side shielded sync state.
 * Only shielded bundle transactions are decoded; no legacy confidential/ring lane
 * logic is involved.
 */
bool ProcessConfirmedBlock(dinero::WalletManager& wallet,
                           uint32_t height,
                           const std::vector<dinero::Transaction>& transactions,
                           std::string* error = nullptr);

/**
 * Replay shielded receive detection for an already-connected block.
 *
 * Unlike ProcessConfirmedBlock(), this is idempotent for wallet rescans:
 * it uses the persisted shielded chain-leaf table to recover the real
 * leaf_index for each output instead of appending duplicate leaves.
 * The wallet must be unlocked so incoming viewing keys can be derived.
 */
bool RescanConfirmedBlock(dinero::WalletManager& wallet,
                          uint32_t height,
                          const std::vector<dinero::Transaction>& transactions,
                          std::string* error = nullptr);

/**
 * Roll back the wallet-side shielded sync state for a disconnected tip block.
 */
bool ProcessDisconnectedBlock(dinero::WalletManager& wallet,
                              uint32_t height,
                              const dinero::Block& block,
                              std::string* error = nullptr);

std::vector<ShieldedNote> ListShieldedNotes(dinero::WalletManager& wallet, bool include_pending);
std::vector<OutgoingShieldedNote> ListOutgoingShieldedNotes(
    dinero::WalletManager& wallet);
uint64_t GetShieldedBalance(dinero::WalletManager& wallet);
uint64_t GetShieldedTreeSize(dinero::WalletManager& wallet);

/** Undo pending note-store mutations when a built shielded wallet
 *  transaction is rejected before entering the mempool. */
bool RollbackPendingTransaction(
    dinero::WalletManager& wallet,
    const std::vector<consensus::shielded::Hash>& spend_nullifiers,
    const std::vector<consensus::shielded::Hash>& pending_commitments,
    std::string* error = nullptr);

/** After the retired pool's activation block commits, restore confirmed
 *  legacy notes marked spent only by an unconfirmed transaction. Mempool
 *  retirement eviction has already made those transactions unmineable. */
bool RestorePendingSpentAfterRetirement(dinero::WalletManager& wallet,
                                        std::string* error = nullptr);

// ── Issue #273: size-aware fee floor ─────────────────────────────────

/// Safety margin (una) added on top of the exact mempool floor by
/// RequiredFeeForTx. The explicit-fee field is fixed-width (8 bytes) so
/// the fee VALUE cannot move the vsize, but proof bytes can drift a few
/// bytes between two otherwise-identical builds.
inline constexpr uint64_t kFeeSizingMarginUna = 16;

/**
 * Minimum fee (una) the mempool will accept for `tx` at `min_fee_rate`
 * (una/vbyte), plus kFeeSizingMarginUna. The mempool's acceptance
 * criterion is `fee / tx.GetVirtualSize() >= min_fee_rate`, so this is
 * `ceil(min_fee_rate * vsize) + margin`. Measure on the FINAL tx shape
 * (bundle attached, witnesses signed) — the v6 shielded bundle counts in
 * base serialization, so attaching it grows vsize by kilobytes.
 */
uint64_t RequiredFeeForTx(const dinero::Transaction& tx, double min_fee_rate);

// ── Phase 3 wave 3b: shield-side bundle attachment ───────────────────

struct AttachShieldResult {
    OpStatus status = OpStatus::InternalError;
    consensus::shielded::Hash commitment{};
    consensus::shielded::Hash spend_secret_key{};
    consensus::shielded::Hash nullifier_key{};
    consensus::shielded::Hash public_key{};
    consensus::shielded::Hash randomness{};
    uint64_t bundle_bytes = 0;
    std::string error;
};

/**
 * Pure helper — given an unsigned transparent envelope, generate a fresh
 * shielded note (sk/pk/randomness), build a one-output bundle that shields
 * `value_una`, and attach it to `tx.shielded_bundle_bytes`. Does NOT persist
 * the note anywhere; the caller is responsible for storing the returned
 * `nullifier_key` + `commitment` + `randomness` if it intends to spend later.
 *
 * Caller responsibilities BEFORE invoking:
 *   - tx.version is a shielded version (legacy v5 or bundle-committing v6)
 *   - tx.vin populated (transparent inputs to be spent)
 *   - tx.vout populated (change output, if any — recipient is shielded)
 *   - tx.lockTime set
 *   - tx.has_explicit_fee = true; tx.explicit_fee = the actual fee
 *   - Witness fields LEFT UNSET (sign transparent inputs AFTER this call;
 *     BIP143 sighash does not commit to shielded_bundle_bytes, so order is OK).
 */
// `cv_bound`: when true, emit cv-bound (0x03/0x04) proofs that bind the
// Pedersen value commitment to the in-circuit note value (audit Critical #1).
// The caller decides this from the tx's expected mining height vs
// Params().shielded_cv_binding_activation_height (see the Attach* wrappers).
// Default false = legacy (0x01/0x02), correct while activation is inert.
// `compact_proofs` is explicit construction intent for the v6 DZE1 profile.
// Runtime wrappers derive it from next-block network rules; pure builders do
// not inspect global chain state. Existing callers default to full proofs.
AttachShieldResult BuildShieldBundleForTx(dinero::Transaction& tx,
                                          uint64_t value_una,
                                          bool cv_bound = false,
                                          bool compact_proofs = false);

/**
 * Wallet-manager-backed wrapper around `BuildShieldBundleForTx` that ALSO
 * persists the new note to the wallet's pending-note store. RPC handler
 * (`wallet.shield`) uses this; tests use the pure helper above.
 *
 * `persist=false` is the dry-run mode for size-aware fee measurement
 * (issue #273): build + attach only, do NOT store the pending note. The
 * resulting tx is for measurement and must be discarded.
 */
AttachShieldResult AttachShieldOutputBundle(dinero::Transaction& tx,
                                            uint64_t value_una,
                                            dinero::WalletManager& wallet,
                                            uint32_t current_height,
                                            bool persist = true);

// ── Phase 3 wave 3c: unshield-side bundle attachment ─────────────────

/// One shielded note being spent. Pure-data: no tree handle.
struct UnshieldNoteInput {
    consensus::shielded::Hash secret_key{};
    consensus::shielded::Hash nullifier_key{};
    consensus::shielded::Hash randomness{};
    consensus::shielded::Hash d{};            ///< 32-byte packed diversifier bound into the note commitment
    consensus::shielded::Hash anchor{};       ///< wallet-tree root at spend time
    uint64_t                  leaf_index = 0;
    uint64_t                  value_una = 0;
    std::array<consensus::shielded::Hash,
               consensus::shielded::TREE_DEPTH> merkle_path{};
    /// Which circuit can spend this note. Travels WITH the note rather than
    /// being passed alongside, because it is fixed at the note's creation: the
    /// spend proof must match the convention the commitment was built under,
    /// and `secret_key` above means different things under each (a
    /// sender-derived note key vs. the recipient-only scalar `s`).
    NoteKeyScheme key_scheme = NoteKeyScheme::LegacySenderKey;
};

struct AttachUnshieldResult {
    OpStatus status = OpStatus::InternalError;
    consensus::shielded::Hash nullifier{};
    consensus::shielded::Hash anchor{};
    uint64_t bundle_bytes = 0;
    uint64_t fee_una = 0;
    std::string error;
};

/// Wallet policy only. Ordinary unshield proofs do not bind the transparent
/// payout; the binding signature must be refreshed after sizing its fee.
struct UnshieldAutoFee {
    double min_fee_rate = 0;
    uint64_t minimum_recipient_una = 546;
};

/**
 * Pure helper — given an unsigned transparent envelope (shielded version, single
 * transparent vout for the unshield recipient, lockTime + explicit_fee
 * already set), generate a Spartan spend proof for `note`, build a
 * bundle with one spend / zero outputs, and attach it to
 * `tx.shielded_bundle_bytes`.
 *
 * Bundle's `value_balance = -note.value_una` (Dinero convention:
 * negative = unshield).
 *
 * Caller responsibilities BEFORE invoking:
 *   - tx.version is a shielded version (legacy v5 or bundle-committing v6)
 *   - tx.vin == empty (unshield has no transparent inputs)
 *   - tx.vout == [{ value = note.value_una - fee_una, scriptPubKey = self_taproot }]
 *   - tx.lockTime + tx.explicit_fee = fee_una set
 *
 * The binding sig commits to that exact transparent envelope. Any
 * downstream mutation of vout (recipient swap, value tweak) breaks
 * verification.
 *
 * With `auto_fee`, treat fee_una as a minimum: measure the attached bundle,
 * adjust the payout and binding signature using the same spend proof, and
 * return the final fee. Failure leaves tx unchanged. No prepared proof or
 * binding secret escapes this call; private covenant notes are unsupported.
 */
AttachUnshieldResult BuildUnshieldBundleForTx(dinero::Transaction& tx,
                                              const UnshieldNoteInput& note,
                                              uint64_t fee_una,
                                              bool cv_bound = false,
                                              std::optional<UnshieldAutoFee> auto_fee = std::nullopt,
                                              bool compact_proofs = false);

/**
 * Wallet-bound wrapper around `BuildUnshieldBundleForTx`. Looks up the
 * confirmed unspent note at `note_leaf_index`, builds the auth path from
 * the wallet-side commitment tree, calls the pure helper, and marks the
 * note pending-spent (`spent=1, spent_height=0`) so the wallet selector
 * does not pick it again before the tx mines.
 *
 * Returns `InvalidParams` if the note is missing, unconfirmed, already
 * spent (or pending-spent), or has insufficient value.
 *
 * `persist=false` is the dry-run mode for size-aware fee measurement
 * (issue #273): build + attach only, do NOT mark the note pending-spent.
 * The resulting tx is for measurement and must be discarded.
 */
AttachUnshieldResult AttachUnshieldInputBundle(dinero::Transaction& tx,
                                               uint64_t note_leaf_index,
                                               uint64_t fee_una,
                                               dinero::WalletManager& wallet,
                                               bool persist = true,
                                               std::optional<UnshieldAutoFee> auto_fee = std::nullopt);

/**
 * Coin selector for unshield: returns the smallest unspent confirmed note
 * with `value_una >= min_value_una`, or std::nullopt if none exists.
 * Used by the RPC to translate `wallet.unshield(amount, fee)` into a
 * concrete `note_leaf_index`.
 */
std::optional<ShieldedNote> SelectUnshieldNote(
    dinero::WalletManager& wallet,
    uint64_t min_value_una);

// ── Phase 3 wave 3d: shielded→shielded self-transfer ─────────────────

struct AttachTransferResult {
    OpStatus status = OpStatus::InternalError;
    consensus::shielded::Hash spend_nullifier{};
    consensus::shielded::Hash spend_anchor{};
    consensus::shielded::Hash out_commitment{};
    consensus::shielded::Hash out_secret_key{};   ///< caller persists for later spend
    consensus::shielded::Hash out_nullifier_key{};
    consensus::shielded::Hash out_public_key{};
    consensus::shielded::Hash out_randomness{};
    uint64_t                  out_value_una = 0;
    uint64_t                  bundle_bytes = 0;
    std::string error;
};

/**
 * Pure helper — given an unsigned shielded envelope with empty vin AND empty vout,
 * spend `note` and create exactly one fresh self-controlled output note
 * with value = note.value_una - fee_una. Bundle's
 * `value_balance = -fee_una` (Dinero convention: net out-of-pool flow,
 * which here is just the miner fee).
 *
 * Caller responsibilities BEFORE invoking:
 *   - tx.version is a shielded version (legacy v5 or bundle-committing v6)
 *   - tx.vin == empty
 *   - tx.vout == empty
 *   - tx.witness_version = 0 (forces SegWit marker so empty-vin/empty-vout
 *     decodes unambiguously)
 *   - tx.explicit_fee = fee_una set
 *
 * Returns the freshly-generated output note's secret material so the
 * wallet wrapper can persist it as a pending note.
 */
AttachTransferResult BuildTransferBundleForTx(dinero::Transaction& tx,
                                              const UnshieldNoteInput& note,
                                              uint64_t fee_una,
                                              bool cv_bound = false,
                                              bool compact_proofs = false);

/**
 * Wallet-bound wrapper. Looks up the note at `note_leaf_index`, builds
 * the auth path, calls the pure helper, marks the old note pending-spent,
 * and registers the new self-output via `AddPendingNote` so the wallet
 * tree picks it up at confirmation time.
 *
 * `persist=false` is the dry-run mode for size-aware fee measurement
 * (issue #273): build + attach only — no pending-spent mark, no pending
 * note. The resulting tx is for measurement and must be discarded.
 */
AttachTransferResult AttachTransferInputBundle(dinero::Transaction& tx,
                                               uint64_t note_leaf_index,
                                               uint64_t fee_una,
                                               dinero::WalletManager& wallet,
                                               bool persist = true);

/**
 * Coin selector for transfer: smallest unspent confirmed note with
 * value_una >= min_value_una (= fee_una + a small dust floor). Identical
 * shape to SelectUnshieldNote; aliased for caller readability.
 */
std::optional<ShieldedNote> SelectTransferNote(
    dinero::WalletManager& wallet,
    uint64_t min_value_una);

// ── Phase 3 wave 3e: multi-spend + change-output self-transfer ───────

/// One freshly-created self-controlled output note in a multi-transfer.
struct TransferOutputMaterial {
    consensus::shielded::Hash commitment{};
    consensus::shielded::Hash secret_key{};
    consensus::shielded::Hash public_key{};
    consensus::shielded::Hash randomness{};
    uint64_t                  value_una = 0;
};

struct AttachMultiTransferResult {
    OpStatus status = OpStatus::InternalError;
    std::vector<consensus::shielded::Hash> spend_nullifiers;
    std::vector<consensus::shielded::Hash> spend_anchors;
    std::vector<TransferOutputMaterial>    outputs;
    uint64_t bundle_bytes = 0;
    std::string error;
};

/**
 * Pure helper — spend N input notes and create M output notes inside a
 * single bundle, with `value_balance = -fee_una`. Caller supplies the
 * spend-side note material as a vector and the desired output values as
 * a vector. Helper generates Spartan proofs for each side, builds the
 * bundle, and attaches it.
 *
 * Constraint: sum(spend.value_una) == sum(output_values) + fee_una.
 *
 * Caller responsibilities BEFORE invoking:
 *   - tx.version is a shielded version (legacy v5 or bundle-committing v6)
 *   - tx.vin == empty, tx.vout == empty, tx.witness_version = 0
 *   - tx.explicit_fee = fee_una set
 */
AttachMultiTransferResult BuildMultiTransferBundleForTx(
    dinero::Transaction& tx,
    const std::vector<UnshieldNoteInput>& spends,
    const std::vector<uint64_t>& output_values,
    uint64_t fee_una,
    bool cv_bound = false,
    bool compact_proofs = false);

/**
 * Wallet-bound wrapper. Looks up each note at the supplied leaf indices,
 * builds auth paths (all anchored at the wallet-tree root), calls the
 * pure helper, marks every spent note pending-spent, and persists every
 * new self-output as a pending note.
 *
 * `persist=false` is the dry-run mode for size-aware fee measurement
 * (issue #273): build + attach only — no pending-spent marks, no pending
 * notes. The resulting tx is for measurement and must be discarded.
 */
AttachMultiTransferResult AttachMultiTransferInputBundle(
    dinero::Transaction& tx,
    const std::vector<uint64_t>& note_leaf_indices,
    const std::vector<uint64_t>& output_values,
    uint64_t fee_una,
    dinero::WalletManager& wallet,
    bool persist = true);

/**
 * Multi-note coin selector. Legacy selection fills smallest notes first.
 * The Auth profile fills largest notes first within its four-input bound,
 * finding a funding subset whenever any permitted subset exists.
 * Returns std::nullopt if total available is insufficient.
 */
std::optional<std::vector<ShieldedNote>> SelectTransferNotesForValue(
    dinero::WalletManager& wallet,
    uint64_t target_value_una);

// ── Phase 5 Wave 3d: any-recipient transfer ──────────────────────────

/// Recipient parameters for an addressed shielded output. All public fields
/// come from `DecodeShieldedAddress`. Before spend-authority activation the
/// commitment retains the legacy sender-derived key. After activation it is
/// bound to both `pk_d_spend` and `nfk_commitment`, separating spend authority
/// from incoming and nullifier viewing authority.
struct AddressedRecipient {
    std::array<uint8_t, 11>     d{};
    /// ivk·P_d — used to ENCRYPT the note so the recipient can find it.
    consensus::shielded::Hash   pk_d{};
    /// s·G — what the note COMMITS to under spend_auth, i.e. who can spend it.
    /// Required when spend_auth is set; the legacy path ignores it.
    consensus::shielded::Hash   pk_d_spend{};
    /// Poseidon(nvk-derived per-note nullifier key, NFKEY_TAG). The sender
    /// can bind it into the note but cannot predict the eventual nullifier.
    consensus::shielded::Hash   nfk_commitment{};
    uint64_t                    value_una = 0;
    std::optional<std::array<uint8_t,512>> covenant_memo;
};

struct AttachAddressedTransferResult {
    OpStatus status = OpStatus::InternalError;
    std::vector<consensus::shielded::Hash> spend_nullifiers;
    consensus::shielded::Hash recipient_commitment{};
    bool                      had_change = false;
    consensus::shielded::Hash change_commitment{};
    consensus::shielded::Hash change_secret_key{};
    consensus::shielded::Hash change_nullifier_key{};
    consensus::shielded::Hash change_public_key{};
    consensus::shielded::Hash change_randomness{};
    consensus::shielded::Hash change_d{};
    NoteKeyScheme             change_key_scheme = NoteKeyScheme::LegacySenderKey;
    uint64_t                  change_value_una = 0;
    uint64_t                  bundle_bytes = 0;
    std::string error;
};

struct OutgoingViewEmissionContext;

/**
 * Pure helper. Spends N input notes and creates one addressed output
 * for `recipient` plus (if `change_value_una > 0`) one self-change
 * output. Bundle's `value_balance = -fee_una`. Constraint:
 * `sum(spend.value_una) == recipient.value_una + change_value_una +
 * fee_una`.
 *
 * The recipient output uses the addressed-transfer convention:
 *   - commitment = NoteCommitment(d_packed, pk_note, value, rcm)
 *     where `pk_note` is selected by the spend-authority activation rule
 *   - encrypted_note = EncryptNoteForRecipient(d, pk_d, plaintext)
 * Before spend-authority activation, change uses the legacy self-recipient
 * convention. In the auth era `change_recipient` is required and change uses
 * the addressed convention; its recipient-derived secret and diversifier are
 * persisted by the wallet wrapper.
 */
/// Optional 512-byte memo for the addressed recipient note. Zero-pad
/// shorter memos; truncate longer ones at the call site. nullptr =
/// all-zero memo (current default).
AttachAddressedTransferResult BuildAddressedTransferBundleForTx(
    dinero::Transaction& tx,
    const std::vector<UnshieldNoteInput>& spends,
    const AddressedRecipient& recipient,
    uint64_t change_value_una,
    uint64_t fee_una,
    const std::array<uint8_t, 512>* recipient_memo = nullptr,
    bool cv_bound = false,
    bool spend_auth = false,
    const AddressedRecipient* change_recipient = nullptr,
    const OutgoingViewEmissionContext* outgoing = nullptr,
    bool compact_proofs = false);

/**
 * Wallet-bound wrapper. Looks up `note_leaf_indices`, decodes
 * `recipient_address`, builds the bundle, marks spends pending-spent,
 * and persists the change note (if any) via `AddPendingNote`.
 *
 * `persist=false` is the dry-run mode for size-aware fee measurement
 * (issue #273): build + attach only — no pending-spent marks, no pending
 * change note. The resulting tx is for measurement and must be discarded.
 */
AttachAddressedTransferResult AttachAddressedTransferInputBundle(
    dinero::Transaction& tx,
    const std::vector<uint64_t>& note_leaf_indices,
    const std::string& recipient_address,
    uint64_t recipient_value_una,
    uint64_t fee_una,
    dinero::WalletManager& wallet,
    const std::string* recipient_memo_utf8 = nullptr,
    bool persist = true,
    const std::array<uint8_t,512>* covenant_memo = nullptr);

// ── Shield-to-recipient: transparent → external dins1 address ─────────
//
// Shares the addressed-output construction with the transfer path: the
// addressed recipient output below is EXTRACTED into one helper so the
// commitment / encryption / proof convention has a SINGLE definition,
// reused by BuildAddressedTransferBundleForTx and the shield-to-recipient
// builder alike.

/// The extracted addressed-recipient output plus its commitment. `planned`
/// is ready to hand to `BuildShieldedBundle` as an output.
struct AddressedRecipientOutput {
    OpStatus status = OpStatus::InternalError;
    std::string error;
    consensus::shielded::PlannedOutput planned;
    consensus::shielded::Hash          commitment{};
    consensus::shielded::ValueCommitment value_commitment{};
    consensus::shielded::Hash          randomness{};
};

/// Wallet/account material and the exact active-tip policy snapshot used to
/// decide whether an addressed output carries envelope v3. The builder keys
/// construction to `current_tip_height`, never a predicted mining height.
struct OutgoingViewEmissionContext {
    consensus::shielded::Hash ovk{};
    uint32_t current_tip_height = 0;
    uint32_t spend_auth_activation_height = UINT32_MAX;
    uint32_t outgoing_activation_height = UINT32_MAX;

    ~OutgoingViewEmissionContext();
};

/**
 * Build ONE addressed recipient output (the shared construction extracted
 * from BuildAddressedTransferBundleForTx):
 *   rcm      = fresh CSPRNG (or `rcm_override` for deterministic tests)
 *   pk_note  = see `spend_auth` below
 *   commitment = NoteCommitment(d_packed, pk_note, value, rcm)
 *   encrypted_note = EncryptNoteForRecipient(d, pk_d, {d,value,rcm,memo})
 *   Spartan output proof + fresh Pedersen rcv + rangeproof nonce.
 *
 * `spend_auth` selects which key the note is committed to, and therefore WHO
 * CAN SPEND IT:
 *   - false (legacy): pk_note = Poseidon(DeriveNoteSpendKey(rcm), 0). `rcm` is
 *     chosen here by the SENDER, so the sender also knows the note's spend key
 *     and can spend the note they sent, at any time, forever.
 *   - true (auth): pk_note =
 *     AuthRecipientCommitmentKey(recipient.pk_d_spend,
 *                                recipient.nfk_commitment).
 *     Spending requires both the recipient-bound scalar `s` (derived from
 *     `ask`, never `ivk`) and the per-note nullifier key derived from `nvk`.
 *
 * Defaults to false for historical callers. Production callers must pass
 * the height-derived Auth flag; a note built under the wrong one is
 * rejected at consensus (version-byte mismatch), not silently mis-accepted.
 *
 * Overrides are for deterministic test vectors and recreation of an already
 * committed private covenant output. Covenant material is derived from a fresh
 * per-contract random seed. Other production callers MUST pass nullptr.
 */
AddressedRecipientOutput BuildAddressedRecipientOutput(
    const AddressedRecipient& recipient,
    const std::array<uint8_t, 512>* recipient_memo = nullptr,
    bool cv_bound = false,
    bool spend_auth = false,
    const consensus::shielded::Hash* rcm_override = nullptr,
    const consensus::shielded::Hash* esk_override = nullptr,
    const OutgoingViewEmissionContext* outgoing = nullptr);

/**
 * Pure helper — given an unsigned transparent envelope (shielded version;
 * transparent vin/change/lockTime/explicit_fee set by the caller like the
 * self-shield path), build a one-output bundle whose single output is
 * addressed to `recipient` (an external dins1 recipient), with
 * `value_balance = +recipient.value_una`. NO shielded spends, NO shielded
 * change (transparent change is handled by the RPC, exactly as self-shield).
 *
 * Mirrors BuildShieldBundleForTx but emits the addressed recipient output
 * (via BuildAddressedRecipientOutput) instead of a zero-diversifier self
 * output. The created note belongs to the RECIPIENT — no self spend key is
 * returned. `result.commitment` = the recipient commitment.
 */
AttachShieldResult BuildAddressedShieldBundleForTx(
    dinero::Transaction& tx,
    const AddressedRecipient& recipient,
    const std::array<uint8_t, 512>* recipient_memo = nullptr,
    bool cv_bound = false,
    bool spend_auth = false,
    const OutgoingViewEmissionContext* outgoing = nullptr,
    bool compact_proofs = false);

/**
 * Wallet-bound wrapper. Decodes `recipient_address` (rejecting a non-dins /
 * wrong-network HRP before any tx work), builds the addressed shield bundle
 * via BuildAddressedShieldBundleForTx, and attaches it to `tx`. Unlike
 * self-shield, it does NOT persist a spendable pending note — the note is
 * the recipient's, so `persist` is accepted only for signature symmetry
 * with AttachShieldOutputBundle (there is no wallet state to mutate).
 */
AttachShieldResult AttachAddressedShieldOutputBundle(
    dinero::Transaction& tx,
    const std::string& recipient_address,
    uint64_t value_una,
    dinero::WalletManager& wallet,
    const std::array<uint8_t, 512>* recipient_memo = nullptr,
    bool persist = true,
    const std::array<uint8_t,512>* covenant_memo = nullptr);

AttachUnshieldResult AttachPrivateCovenantInputBundle(dinero::Transaction& tx,
    uint64_t leaf_index, const consensus::shielded::Hash& expected_commitment,
    dinero::WalletManager& wallet, bool persist = true);

} // namespace dinero::wallet::shielded_ops
