#include "consensus/chainparams.h"
#include "consensus/covenant_activation.h"
#include "consensus/covenants.h"
#include "consensus/dinero_shielded_release.h"
#include "consensus/interfaces/iutxo_provider.h"
#include "consensus/script_interpreter.h"
#include "consensus/transaction_validator.h"
#include "consensus/tx_validation.h"
#include "consensus/utxo_entry.h"
#include "primitives/hash_domains.h"
#include "primitives/transaction.h"
#include "primitives/uint256.h"
#include "policy/covenant_relay_policy.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace {

using dinero::Chain;
using dinero::ChainParams;
using dinero::ConsensusChecksum;
using dinero::OutPoint;
using dinero::Params;
using dinero::SelectParams;
using dinero::Transaction;
using dinero::TransactionValidator;
using dinero::TxId;
using dinero::TxInput;
using dinero::TxOutput;
using dinero::consensus::CovenantActivationParams;
using dinero::consensus::PrecomputedTransactionData;
using dinero::consensus::ContractState;
using dinero::consensus::IUTXOProvider;
using dinero::consensus::UTXOEntry;

class OneCoinProvider final : public IUTXOProvider {
public:
    OneCoinProvider(OutPoint outpoint, UTXOEntry coin)
        : outpoint_(std::move(outpoint)), coin_(std::move(coin)) {}

    std::optional<UTXOEntry> GetUTXO(
        const OutPoint& outpoint) const override {
        if (outpoint == outpoint_) return coin_;
        return std::nullopt;
    }

    bool AddUTXO(const OutPoint&, const UTXOEntry&) override {
        return false;
    }
    bool SpendUTXO(const OutPoint&, uint32_t) override {
        return false;
    }
    bool DeleteUTXO(const OutPoint&) override {
        return false;
    }
    bool HasUTXO(const OutPoint& outpoint) const override {
        return outpoint == outpoint_;
    }

private:
    OutPoint outpoint_;
    UTXOEntry coin_;
};

TEST(CovenantActivation, ProductionNetworksPinReviewedActivationPolicy) {
    SelectParams(Chain::MAINNET);
    EXPECT_EQ(Params().taproot_scriptpath_activation_height, 1U);
    EXPECT_EQ(Params().ctv_activation_height, 100000U);
    EXPECT_EQ(Params().csfs_activation_height, UINT32_MAX);
    EXPECT_EQ(Params().txhash_activation_height, UINT32_MAX);
    EXPECT_EQ(Params().ccv_activation_height, 100000U);
    EXPECT_EQ(CovenantActivationParams::CovenantFlags(99999, Params()),
              dinero::consensus::SCRIPT_VERIFY_NONE);
    EXPECT_EQ(CovenantActivationParams::CovenantFlags(100000, Params()),
              dinero::consensus::SCRIPT_VERIFY_CHECKTEMPLATEVERIFY |
                  dinero::consensus::SCRIPT_VERIFY_CHECKCONTRACT);
    EXPECT_EQ(CovenantActivationParams::CovenantFlags(UINT32_MAX, Params()),
              dinero::consensus::SCRIPT_VERIFY_CHECKTEMPLATEVERIFY |
                  dinero::consensus::SCRIPT_VERIFY_CHECKCONTRACT);

    SelectParams(Chain::TESTNET);
    EXPECT_EQ(Params().taproot_scriptpath_activation_height, 200U);
    EXPECT_EQ(Params().ctv_activation_height, UINT32_MAX);
    EXPECT_EQ(Params().ccv_activation_height, UINT32_MAX);
    EXPECT_EQ(Params().csfs_activation_height, UINT32_MAX);
    EXPECT_EQ(Params().txhash_activation_height, UINT32_MAX);
    EXPECT_EQ(CovenantActivationParams::CovenantFlags(
                  UINT32_MAX, Params()),
              dinero::consensus::SCRIPT_VERIFY_NONE);
}

TEST(CovenantActivation, RegtestExercisesReviewedCovenants) {
    SelectParams(Chain::REGTEST);
    EXPECT_FALSE(CovenantActivationParams::IsScriptPathActive(19, Params()));
    EXPECT_TRUE(CovenantActivationParams::IsScriptPathActive(20, Params()));
    EXPECT_EQ(CovenantActivationParams::CovenantFlags(19, Params()),
              dinero::consensus::SCRIPT_VERIFY_NONE);
    EXPECT_EQ(CovenantActivationParams::CovenantFlags(20, Params()),
              dinero::consensus::SCRIPT_VERIFY_CHECKTEMPLATEVERIFY |
                  dinero::consensus::SCRIPT_VERIFY_CHECKCONTRACT);
    EXPECT_EQ(Params().csfs_activation_height, UINT32_MAX);
    EXPECT_EQ(Params().txhash_activation_height, UINT32_MAX);
}

TEST(CovenantActivation, RelayPolicyRejectsDormantRevealedOpcodes) {
    ChainParams params{};
    params.taproot_scriptpath_activation_height = 1;
    params.ctv_activation_height = 20;
    params.ccv_activation_height = 30;
    params.csfs_activation_height = UINT32_MAX;
    params.txhash_activation_height = UINT32_MAX;

    auto transactionWithScript = [](std::vector<uint8_t> tapscript) {
        Transaction tx;
        tx.vin.emplace_back();
        tx.vout.emplace_back(
            dinero::AmountUna::Una(1),
            std::vector<uint8_t>{dinero::consensus::OP_TRUE});
        tx.vin[0].witness = {
            std::move(tapscript),
            std::vector<uint8_t>(33, 0xc0)};
        return tx;
    };

    std::vector<std::vector<uint8_t>> p2trScripts{
        std::vector<uint8_t>(34, 0x00)};
    p2trScripts[0][0] = dinero::consensus::OP_1;
    p2trScripts[0][1] = 32;

    std::string reason;
    const Transaction ctv = transactionWithScript(
        {dinero::consensus::OP_CHECKTEMPLATEVERIFY});
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        ctv, p2trScripts, 19, params, &reason));
    EXPECT_NE(reason.find("OP_CHECKTEMPLATEVERIFY"), std::string::npos);
    EXPECT_TRUE(dinero::policy::IsCovenantRelayStandard(
        ctv, p2trScripts, 20, params));

    const Transaction ccv = transactionWithScript(
        {dinero::consensus::OP_CHECKCONTRACTVERIFY});
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        ccv, p2trScripts, 29, params, &reason));
    EXPECT_TRUE(dinero::policy::IsCovenantRelayStandard(
        ccv, p2trScripts, 30, params));

    const Transaction csfs = transactionWithScript(
        {dinero::consensus::OP_CHECKSIGFROMSTACK});
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        csfs, p2trScripts, UINT32_MAX, params, &reason));

    const Transaction csfsVerify = transactionWithScript(
        {dinero::consensus::OP_CHECKSIGFROMSTACKVERIFY});
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        csfsVerify, p2trScripts, UINT32_MAX, params, &reason));

    const Transaction txhash = transactionWithScript(
        {dinero::consensus::OP_TXHASH});
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        txhash, p2trScripts, UINT32_MAX, params, &reason));

    Transaction annexedCtv = ctv;
    annexedCtv.vin[0].witness.push_back({0x50, 0x01});
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        annexedCtv, p2trScripts, 19, params, &reason));

    // Opcode bytes inside pushed data are not executable and must not trigger
    // policy. Key-path witnesses and ordinary tapscripts remain unaffected.
    const Transaction pushedBytes = transactionWithScript({
        4,
        dinero::consensus::OP_CHECKTEMPLATEVERIFY,
        dinero::consensus::OP_CHECKCONTRACTVERIFY,
        dinero::consensus::OP_TXHASH,
        dinero::consensus::OP_CHECKSIGFROMSTACK});
    EXPECT_TRUE(dinero::policy::IsCovenantRelayStandard(
        pushedBytes, p2trScripts, 1, params));

    Transaction keyPath;
    keyPath.vin.emplace_back();
    keyPath.vin[0].witness = {std::vector<uint8_t>(64, 0x01)};
    EXPECT_TRUE(dinero::policy::IsCovenantRelayStandard(
        keyPath, p2trScripts, 1, params));

    Transaction nonTaprootWitness;
    nonTaprootWitness.vin.emplace_back();
    nonTaprootWitness.vin[0].witness = {
        {dinero::consensus::OP_CHECKCONTRACTVERIFY},
        std::vector<uint8_t>(33, 0xc0)};
    const std::vector<std::vector<uint8_t>> p2wshPrevout{
        std::vector<uint8_t>(34, 0x00)};
    EXPECT_TRUE(dinero::policy::IsCovenantRelayStandard(
        nonTaprootWitness, p2wshPrevout, 1, params));

    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        ctv, {}, 19, params, &reason));
    EXPECT_NE(reason.find("missing spent output scripts"), std::string::npos);

    // Pin production relay policy on both sides of the authorized boundary.
    SelectParams(Chain::MAINNET);
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        ctv, p2trScripts, 99999, Params(), &reason));
    EXPECT_TRUE(dinero::policy::IsCovenantRelayStandard(
        ctv, p2trScripts, 100000, Params(), &reason));
    EXPECT_FALSE(dinero::policy::IsCovenantRelayStandard(
        ccv, p2trScripts, 99999, Params(), &reason));
    EXPECT_TRUE(dinero::policy::IsCovenantRelayStandard(
        ccv, p2trScripts, 100000, Params(), &reason));
}

TEST(CovenantActivation, ConsensusChecksumCommitsToEveryActivationHeight) {
    SelectParams(Chain::MAINNET);
    // Pin Auth/private covenants at 110000; DNRS and contextual locks at 111000.
    EXPECT_EQ(Params().contextual_locks_activation_height, 111000U);
    EXPECT_EQ(Params().sixty_second_activation_height, 150000U);
    // The dormant predecessor retains its exact historical fingerprint, from
    // before the Dinero pool: StoredDataChecksum leaves the pool out.
    auto dormant = Params();
    dormant.shielded_compact_activation_height = UINT32_MAX;
    dormant.sixty_second_activation_height = UINT32_MAX;
    dormant.release_v8113_activation_height = UINT32_MAX;
    dormant.orchard_activation_height = UINT32_MAX;
    dormant.orchard_branch_id = 0;
    dormant.orchard_catalog_commitment_activation_height = UINT32_MAX;
    dormant.coinbase_structure_activation_height = UINT32_MAX;
    EXPECT_EQ(
        dinero::consensus::StoredDataChecksum(dormant),
        "3f288229f948021a52652574e9c1a0f173de0ff2782ab1b6139ebafe2c3e3de4");

    const auto selected = ConsensusChecksum(Params());
    auto changed_branch = Params(); ++changed_branch.orchard_branch_id;
    EXPECT_NE(ConsensusChecksum(changed_branch), selected);
    auto changed_height = Params(); ++changed_height.orchard_activation_height;
    EXPECT_NE(ConsensusChecksum(changed_height), selected);
    auto changed_catalog = Params(); ++changed_catalog.orchard_catalog_commitment_activation_height;
    EXPECT_NE(ConsensusChecksum(changed_catalog), selected);

    ChainParams baseline{};
    const std::string checksum = ConsensusChecksum(baseline);

    auto expect_committed = [&](uint32_t ChainParams::*field) {
        ChainParams changed = baseline;
        changed.*field = 42;
        EXPECT_NE(ConsensusChecksum(changed), checksum);
    };

    expect_committed(&ChainParams::taproot_scriptpath_activation_height);
    expect_committed(&ChainParams::ctv_activation_height);
    expect_committed(&ChainParams::csfs_activation_height);
    expect_committed(&ChainParams::txhash_activation_height);
    expect_committed(&ChainParams::ccv_activation_height);
    expect_committed(&ChainParams::shielded_activation_height);
    expect_committed(&ChainParams::shielded_input_binding_activation_height);
    expect_committed(&ChainParams::shielded_cv_binding_activation_height);
    expect_committed(&ChainParams::shielded_epoch_reset_height);
    expect_committed(&ChainParams::shielded_spend_auth_activation_height);
    expect_committed(&ChainParams::shielded_spend_auth_epoch_reset_height);
    expect_committed(&ChainParams::shielded_private_covenant_activation_height);
    expect_committed(&ChainParams::shielded_outgoing_recovery_activation_height);
    expect_committed(&ChainParams::shielded_coinbase_reject_activation_height);
    expect_committed(&ChainParams::coinbase_structure_activation_height);

    // state_commitment_v1 joined the checksum with its dormant wiring.
    expect_committed(&ChainParams::state_commitment_activation_height);
    expect_committed(&ChainParams::contextual_locks_activation_height);
    expect_committed(&ChainParams::sixty_second_activation_height);
    expect_committed(&ChainParams::shielded_compact_activation_height);
}

TEST(CovenantActivation, HighLevelValidationUsesSpendHeightNotCoinHeight) {
    SelectParams(Chain::REGTEST);

    Transaction tx;
    TxInput input;
    input.prevout.txid = TxId(dinero::uint256::FromHexUnsafe(
        "0000000000000000000000000000000000000000000000000000000000000042"));
    input.prevout.vout = 0;
    tx.vin.push_back(input);
    tx.vout.emplace_back(
        dinero::AmountUna::Una(9'000),
        std::vector<uint8_t>{dinero::consensus::OP_TRUE});

    const auto template_hash =
        dinero::consensus::ComputeCTVHash(tx, 0);
    std::vector<uint8_t> script{32};
    script.insert(
        script.end(), template_hash.begin(), template_hash.end());
    script.push_back(
        static_cast<uint8_t>(
            dinero::consensus::OP_CHECKTEMPLATEVERIFY));

    const auto leaf_hash =
        dinero::consensus::TapLeafHash(0xc0, script);
    ASSERT_EQ(leaf_hash.size(), 32U);
    std::array<uint8_t, 32> merkle_root{};
    std::copy(
        leaf_hash.begin(), leaf_hash.end(), merkle_root.begin());

    // A deterministic NUMS-style internal key is sufficient for this
    // activation-path test; no key-path secret is used.
    ContractState key_seed{};
    key_seed.stateHash[31] = 1;
    std::array<uint8_t, 32> internal_key{};
    ASSERT_TRUE(dinero::consensus::DeriveContractInternalKey(
        key_seed, internal_key));

    std::vector<uint8_t> spent_script;
    uint8_t parity = 0;
    ASSERT_TRUE(dinero::consensus::ComputeContractOutputScript(
        key_seed, merkle_root, spent_script, &parity));

    std::vector<uint8_t> control_block{
        static_cast<uint8_t>(0xc0 | parity)};
    control_block.insert(
        control_block.end(), internal_key.begin(), internal_key.end());
    tx.vin[0].witness = {script, control_block};

    const OutPoint outpoint{tx.vin[0].prevout.txid, 0};
    OneCoinProvider provider(
        outpoint,
        UTXOEntry(
            dinero::AmountUna::Una(10'000), spent_script,
            1 /* coin creation height */, false));

    // Script path and CTV activate at validation height 20 even though the
    // spent coin was created before activation.
    const auto result =
        TransactionValidator::ValidateTransaction(tx, &provider, 20, dinero::Params());
    EXPECT_TRUE(result.valid) << result.error;
    EXPECT_EQ(result.total_fee, dinero::AmountUna::Una(1'000));
}

TEST(CovenantActivation, MainnetBoundaryEnforcesCtvAtBlock100000) {
    SelectParams(Chain::MAINNET);

    Transaction tx;
    TxInput input;
    input.prevout.txid = TxId(dinero::uint256::FromHexUnsafe(
        "0000000000000000000000000000000000000000000000000000000000000080"));
    input.prevout.vout = 0;
    tx.vin.push_back(input);
    tx.vout.emplace_back(
        dinero::AmountUna::Una(9'000),
        std::vector<uint8_t>{dinero::consensus::OP_TRUE});

    auto wrong_hash = dinero::consensus::ComputeCTVHash(tx, 0);
    wrong_hash[0] ^= 0x01;
    std::vector<uint8_t> script{32};
    script.insert(script.end(), wrong_hash.begin(), wrong_hash.end());
    script.push_back(static_cast<uint8_t>(
        dinero::consensus::OP_CHECKTEMPLATEVERIFY));

    const auto leaf_hash = dinero::consensus::TapLeafHash(0xc0, script);
    ASSERT_EQ(leaf_hash.size(), 32U);
    std::array<uint8_t, 32> merkle_root{};
    std::copy(leaf_hash.begin(), leaf_hash.end(), merkle_root.begin());

    ContractState key_seed{};
    key_seed.stateHash[31] = 2;
    std::array<uint8_t, 32> internal_key{};
    ASSERT_TRUE(dinero::consensus::DeriveContractInternalKey(
        key_seed, internal_key));

    std::vector<uint8_t> spent_script;
    uint8_t parity = 0;
    ASSERT_TRUE(dinero::consensus::ComputeContractOutputScript(
        key_seed, merkle_root, spent_script, &parity));

    std::vector<uint8_t> control_block{
        static_cast<uint8_t>(0xc0 | parity)};
    control_block.insert(
        control_block.end(), internal_key.begin(), internal_key.end());
    tx.vin[0].witness = {script, control_block};

    const OutPoint outpoint{tx.vin[0].prevout.txid, 0};
    OneCoinProvider provider(
        outpoint,
        UTXOEntry(
            dinero::AmountUna::Una(10'000), spent_script,
            1 /* coin creation height */, false));

    // The deliberately wrong template remains historical NOP4 through block
    // 99,999 and is rejected from the activation block onward.
    const auto before =
        TransactionValidator::ValidateTransaction(tx, &provider, 99999, dinero::Params());
    EXPECT_TRUE(before.valid) << before.error;
    const auto former_boundary =
        TransactionValidator::ValidateTransaction(tx, &provider, 100000, dinero::Params());
    EXPECT_FALSE(former_boundary.valid);
    const auto sentinel =
        TransactionValidator::ValidateTransaction(tx, &provider, UINT32_MAX, dinero::Params());
    EXPECT_FALSE(sentinel.valid);

    // Mixed-version compatibility: a legacy node with the former dormant
    // parameters accepts the activation-valid transaction set, but also fails
    // to reject this deliberately invalid CTV spend. This pins the deployment
    // requirement: old nodes do not fork on valid upgraded blocks, yet they
    // cannot remain validators at or after block 100,000.
    auto& legacy = dinero::MutableParams();
    const uint32_t saved_ctv = legacy.ctv_activation_height;
    const uint32_t saved_ccv = legacy.ccv_activation_height;
    legacy.ctv_activation_height = UINT32_MAX;
    legacy.ccv_activation_height = UINT32_MAX;
    const auto legacy_result =
        TransactionValidator::ValidateTransaction(tx, &provider, 100000, dinero::Params());
    legacy.ctv_activation_height = saved_ctv;
    legacy.ccv_activation_height = saved_ccv;
    EXPECT_TRUE(legacy_result.valid) << legacy_result.error;
}

TEST(CovenantActivation, CtvPrecomputationMatchesCanonicalHashing) {
    Transaction tx;
    for (uint32_t index = 0; index < 32; ++index) {
        TxInput input;
        dinero::uint256 txid;
        txid.data[0] = static_cast<uint8_t>(index + 1);
        input.prevout.txid = TxId(txid);
        input.prevout.vout = index;
        input.sequence = 0xfffffffeU - index;
        if (index == 7) {
            input.scriptSig = {0x01, 0x42};
        }
        tx.vin.push_back(std::move(input));

        tx.vout.emplace_back(
            dinero::AmountUna::Una(1'000 + index),
            std::vector<uint8_t>{
                dinero::consensus::OP_TRUE,
                static_cast<uint8_t>(index)});
    }

    const PrecomputedTransactionData precomputed(tx);
    for (uint32_t index = 0; index < tx.vin.size(); ++index) {
        std::array<uint8_t, 32> direct{};
        std::array<uint8_t, 32> cached{};
        ASSERT_TRUE(dinero::consensus::TryComputeCTVHash(
            tx, index, direct));
        ASSERT_TRUE(dinero::consensus::TryComputeCTVHash(
            tx, index, cached, &precomputed));
        EXPECT_EQ(cached, direct);
    }

    Transaction other = tx;
    const PrecomputedTransactionData wrong_transaction(other);
    std::array<uint8_t, 32> rejected{};
    EXPECT_FALSE(dinero::consensus::TryComputeCTVHash(
        tx, 0, rejected, &wrong_transaction));

    tx.has_explicit_fee = true;
    const PrecomputedTransactionData ineligible(tx);
    EXPECT_FALSE(ineligible.TryComputeCTVHash(0, rejected));
}

TEST(CovenantActivation, LegacyCtvReceivesSharedPrecomputation) {
    SelectParams(Chain::REGTEST);

    Transaction tx;
    tx.vin.emplace_back();
    tx.vout.emplace_back(
        dinero::AmountUna::Una(1'000),
        std::vector<uint8_t>{dinero::consensus::OP_TRUE});

    const auto template_hash = dinero::consensus::ComputeCTVHash(tx, 0);
    std::vector<uint8_t> covenant_script{32};
    covenant_script.insert(
        covenant_script.end(), template_hash.begin(), template_hash.end());
    covenant_script.push_back(
        static_cast<uint8_t>(
            dinero::consensus::OP_CHECKTEMPLATEVERIFY));

    const PrecomputedTransactionData matching(tx);
    EXPECT_TRUE(dinero::consensus::verifyScript(
        {}, covenant_script, {}, tx, 0, 1'000,
        {}, {}, {}, {}, 20, dinero::Params(), &matching));

    // A precomputation object is transaction-bound. This intentionally
    // mismatched object proves that the canonical legacy/P2SH entry point
    // forwards the shared object into OP_CTV instead of silently rebuilding
    // transaction-wide hashes for every execution.
    Transaction other = tx;
    other.lockTime = 1;
    const PrecomputedTransactionData mismatched(other);
    EXPECT_FALSE(dinero::consensus::verifyScript(
        {}, covenant_script, {}, tx, 0, 1'000,
        {}, {}, {}, {}, 20, dinero::Params(), &mismatched));
}

} // namespace
