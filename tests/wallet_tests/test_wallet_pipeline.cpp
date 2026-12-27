/**
 * @file test_wallet_pipeline.cpp
 * @brief Wallet pipeline tests (v0.12.0) - Proof Layer 2
 *
 * Four-Layer Proof System:
 * 1. Structural Correctness ✅ (compile-time guarantees)
 * 2. Deterministic Unit Tests ⚙️ (this file)
 * 3. Mempool Round-Trip 💸 (integration tests)
 * 4. CLI Integration 🧠 (end-to-end tests)
 *
 * Test Coverage:
 * - Coin selection (BnB, greedy fallback, dust handling)
 * - Transaction sizing and fee calculation
 * - Batch payment calculation
 *
 * Phase M.3: Updated to use CanonicalWalletUTXO (the single canonical UTXO type)
 */

#include "wallet/coin_selection.h"
#include "wallet/unsigned_tx_builder.h"
#include "wallet/batch_transaction_builder.h"
#include "wallet/transaction_builder.h"
#include "wallet/canonical_wallet_utxo.h"  // Phase M.3: Canonical UTXO type
#include "wallet/taproot_keys.h"  // For real Taproot key generation
#include "address/addr_codec.h"   // For CreateP2TRScriptPubKey
#include "../../qt/src/sendmaxpolicy.h"  // "Max" in the desktop wallet
#include <algorithm>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <iomanip>
#include <random>
#include <tuple>

using namespace dinero;

// ═══════════════════════════════════════════════════════════════════════════
// Test Utilities
// ═══════════════════════════════════════════════════════════════════════════

#define TEST(name) \
    void test_##name(); \
    struct TestRunner_##name { \
        TestRunner_##name() { \
            std::cout << "Running: " << #name << "..." << std::flush; \
            test_##name(); \
            std::cout << " ✅" << std::endl; \
        } \
    } test_runner_##name; \
    void test_##name()

#define ASSERT_EQ(a, b) \
    do { \
        if ((a) != (b)) { \
            std::cerr << "\n  ❌ ASSERT_EQ failed at " << __FILE__ << ":" << __LINE__ << "\n" \
                      << "    Expected: " << (b) << "\n" \
                      << "    Got:      " << (a) << std::endl; \
            std::exit(1); \
        } \
    } while(0)

#define ASSERT_TRUE(cond) \
    do { \
        if (!(cond)) { \
            std::cerr << "\n  ❌ ASSERT_TRUE failed at " << __FILE__ << ":" << __LINE__ << "\n" \
                      << "    Condition: " << #cond << std::endl; \
            std::exit(1); \
        } \
    } while(0)

#define ASSERT_FALSE(cond) \
    do { \
        if (cond) { \
            std::cerr << "\n  ❌ ASSERT_FALSE failed at " << __FILE__ << ":" << __LINE__ << "\n" \
                      << "    Condition: " << #cond << std::endl; \
            std::exit(1); \
        } \
    } while(0)

// Helper: Create test x-only pubkey with BIP341 taptweak
std::array<uint8_t, 32> makeTestXOnlyPubkey(uint32_t index) {
    // BIP86/BIP341: Generate tweaked x-only pubkey for scriptPubKey
    std::array<uint8_t, 32> internal_privkey;
    std::array<uint8_t, 32> internal_xonly_pubkey;
    int parity;

    // Generate internal keypair
    if (!TaprootKeys::GenerateKeypair(internal_privkey, internal_xonly_pubkey, parity)) {
        // Fallback if generation fails (should never happen)
        std::array<uint8_t, 32> fallback;
        fallback.fill(0);
        fallback[0] = 0x01;
        fallback[31] = static_cast<uint8_t>(index);
        return fallback;
    }

    // Apply BIP341 taptweak
    std::array<uint8_t, 32> tweaked_privkey = internal_privkey;
    if (!TaprootKeys::TweakPrivkey(tweaked_privkey, internal_xonly_pubkey)) {
        // Return untweaked key if tweak fails
        return internal_xonly_pubkey;
    }

    // Derive tweaked x-only pubkey
    std::array<uint8_t, 32> tweaked_xonly_pubkey;
    int tweaked_parity;
    if (!TaprootKeys::DeriveXOnlyPubkey(tweaked_privkey, tweaked_xonly_pubkey, tweaked_parity)) {
        // Return untweaked key if derivation fails
        return internal_xonly_pubkey;
    }

    return tweaked_xonly_pubkey;  // Return BIP341 tweaked key
}

// Helper: Create test UTXO (Phase M.3: Uses CanonicalWalletUTXO, Taproot from genesis)
CanonicalWalletUTXO makeUTXO(uint64_t value, const std::string& txid_hex, uint32_t vout) {
    CanonicalWalletUTXO utxo;
    utxo.value = AmountUna::Una(value);
    utxo.txid = uint256::FromHexUnsafe(txid_hex);  // Phase M.0: uint256 identity
    utxo.vout = vout;

    // Generate real Taproot scriptPubKey using deterministic x-only pubkey
    // Use txid's first 4 bytes as index for deterministic key generation
    uint32_t key_index = (utxo.txid.data[0] << 24) |
                        (utxo.txid.data[1] << 16) |
                        (utxo.txid.data[2] << 8) |
                        utxo.txid.data[3];
    std::array<uint8_t, 32> xonly_pubkey = makeTestXOnlyPubkey(key_index);

    // Create proper P2TR scriptPubKey from x-only pubkey
    std::vector<uint8_t> witness_program(xonly_pubkey.begin(), xonly_pubkey.end());
    utxo.spk = CreateP2TRScriptPubKey(witness_program);  // Real Taproot scriptPubKey!

    utxo.height = 100;  // Confirmed (10+ confirmations)
    utxo.is_coinbase = false;
    utxo.path = "m/86'/1447'/0'/0/0";  // BIP86 Taproot (1447 = Dinero)
    return utxo;
}

// ═══════════════════════════════════════════════════════════════════════════
// A. COIN SELECTION TESTS
// ═══════════════════════════════════════════════════════════════════════════

TEST(coin_selection_success) {
    // Basic coin selection succeeds with sufficient funds
    std::vector<CanonicalWalletUTXO> utxos = {
        makeUTXO(100000, "1111111111111111111111111111111111111111111111111111111111111111", 0),
        makeUTXO(200000, "2222222222222222222222222222222222222222222222222222222222222222", 0),
        makeUTXO(300000, "3333333333333333333333333333333333333333333333333333333333333333", 0)
    };

    uint64_t target = 250000;
    uint64_t fee_rate = 1;
    size_t num_outputs = 1;

    auto result = CoinSelector::SelectCoins(utxos, target, fee_rate, num_outputs);

    ASSERT_TRUE(result.success);
    ASSERT_TRUE(result.selected_coins.size() >= 1);
    ASSERT_TRUE(result.total_value >= target);
}

TEST(coin_selection_prefers_smaller_sufficient_total) {
    std::vector<CanonicalWalletUTXO> utxos = {
        makeUTXO(100000, "1111111111111111111111111111111111111111111111111111111111111111", 0),
        makeUTXO(100000, "2222222222222222222222222222222222222222222222222222222222222222", 0),
        makeUTXO(100000, "3333333333333333333333333333333333333333333333333333333333333333", 0),
        makeUTXO(100000, "4444444444444444444444444444444444444444444444444444444444444444", 0),
        makeUTXO(100000, "5555555555555555555555555555555555555555555555555555555555555555", 0),
        makeUTXO(100000, "6666666666666666666666666666666666666666666666666666666666666666", 0),
        makeUTXO(100000, "7777777777777777777777777777777777777777777777777777777777777777", 0),
        makeUTXO(100000, "8888888888888888888888888888888888888888888888888888888888888888", 0),
        makeUTXO(100000, "9999999999999999999999999999999999999999999999999999999999999999", 0),
        makeUTXO(100000, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 0),
        makeUTXO(900000, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", 0),
        makeUTXO(1000000, "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc", 0),
        makeUTXO(2000000, "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd", 0),
    };

    uint64_t target = 800000;
    uint64_t fee_rate = 1;
    size_t num_outputs = 1;

    auto result = CoinSelector::SelectCoins(utxos, target, fee_rate, num_outputs);

    ASSERT_TRUE(result.success);
    ASSERT_EQ(result.total_value, 900000);
    ASSERT_EQ(result.selected_coins.size(), 1);
}

TEST(coin_selection_insufficient_funds) {
    // Coin selection fails with insufficient funds
    std::vector<CanonicalWalletUTXO> utxos = {
        makeUTXO(100000, "4444444444444444444444444444444444444444444444444444444444444444", 0)
    };

    uint64_t target = 200000;  // More than available
    uint64_t fee_rate = 1;
    size_t num_outputs = 1;

    auto result = CoinSelector::SelectCoins(utxos, target, fee_rate, num_outputs);

    ASSERT_FALSE(result.success);
    ASSERT_FALSE(result.error.empty());
}

TEST(coin_selection_dust_handling) {
    // Dust UTXOs can still be selected if needed
    std::vector<CanonicalWalletUTXO> utxos = {
        makeUTXO(100, "5555555555555555555555555555555555555555555555555555555555555555", 0),      // Dust (< 546)
        makeUTXO(200, "6666666666666666666666666666666666666666666666666666666666666666", 0),      // Dust
        makeUTXO(100000, "7777777777777777777777777777777777777777777777777777777777777777", 0)    // Valid
    };

    uint64_t target = 50000;
    uint64_t fee_rate = 1;
    size_t num_outputs = 1;

    auto result = CoinSelector::SelectCoins(utxos, target, fee_rate, num_outputs);

    ASSERT_TRUE(result.success);
    ASSERT_TRUE(result.total_value >= target);
}

// ═══════════════════════════════════════════════════════════════════════════
// B. TRANSACTION SIZING TESTS
// ═══════════════════════════════════════════════════════════════════════════

TEST(transaction_size_estimation) {
    // Transaction size estimation is reasonable
    size_t size_1in_1out = CoinSelector::EstimateTransactionSize(1, 1);
    size_t size_1in_2out = CoinSelector::EstimateTransactionSize(1, 2);
    size_t size_2in_1out = CoinSelector::EstimateTransactionSize(2, 1);

    // More outputs → larger size
    ASSERT_TRUE(size_1in_2out > size_1in_1out);

    // More inputs → larger size
    ASSERT_TRUE(size_2in_1out > size_1in_1out);

    // Estimator returns BIP141 virtual size (Transaction::GetVirtualSize()),
    // matching the mempool's fee-rate denominator.
    //
    // For 1-in/1-out P2TR key-path:
    //   base    = version(4) + ins(1) + outs(1) + locktime(4) + 1*41 + 1*43 = 94
    //   witness = marker+flag(2) + 1*66 = 68
    //   weight  = base*4 + witness = 376 + 68 = 444
    //   vsize   = (weight + 3) / 4 = 111
    ASSERT_EQ(size_1in_1out, 111U);
    ASSERT_EQ(size_1in_2out, 154U);   // +43 non-witness output
    ASSERT_EQ(size_2in_1out, 169U);   // +41 non-witness +66 witness for extra input
}

TEST(fee_calculation) {
    // Fee calculation is correct
    size_t tx_size = 200;  // vbytes
    uint64_t fee_rate = 10;  // una/vbyte

    uint64_t fee = CoinSelector::CalculateFee(tx_size, fee_rate);

    ASSERT_EQ(fee, 2000);  // 200 × 10 = 2000
}

// ═══════════════════════════════════════════════════════════════════════════
// C. BATCH TRANSACTION TESTS
// ═══════════════════════════════════════════════════════════════════════════

TEST(batch_payment_total_calculation) {
    // Calculate total amount for batch payments
    std::vector<BatchPayment> payments = {
        {"din1q1", 100000},
        {"din1q2", 200000},
        {"din1q3", 300000}
    };

    uint64_t total = BatchTransactionBuilder::calculateTotalAmount(payments);

    ASSERT_EQ(total, 600000);
}

TEST(batch_payment_empty_check) {
    // Empty batch should have zero total
    std::vector<BatchPayment> payments = {};

    uint64_t total = BatchTransactionBuilder::calculateTotalAmount(payments);

    ASSERT_EQ(total, 0);
}

// ═══════════════════════════════════════════════════════════════════════════
// D. UNSIGNED BUILDER SIZE ESTIMATION TESTS
// ═══════════════════════════════════════════════════════════════════════════

TEST(unsigned_builder_size_estimation_matches_coin_selector) {
    // UnsignedTxBuilder delegates to CoinSelector so the two can never drift.
    // Both return BIP141 vsize (Transaction::GetVirtualSize()), matching the
    // mempool's fee-rate denominator.
    ASSERT_EQ(UnsignedTxBuilder::EstimateTransactionSize(1, 1),
              CoinSelector::EstimateTransactionSize(1, 1));
    ASSERT_EQ(UnsignedTxBuilder::EstimateTransactionSize(2, 3),
              CoinSelector::EstimateTransactionSize(2, 3));
    ASSERT_EQ(UnsignedTxBuilder::EstimateTransactionSize(5, 2),
              CoinSelector::EstimateTransactionSize(5, 2));
}

// Called by main(): the network of the addresses is not set up before it.
void test_unsigned_builder_fee_is_what_the_outputs_leave() {
    // The wallet refuses to sign a payment whose stated fee is another one.
    // So a payment without a change output must state its whole fee as well.
    const std::string address = "din1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqz5z3qg";
    for (size_t inputs = 1; inputs <= 3; ++inputs) {
        std::vector<CanonicalWalletUTXO> coins;
        for (size_t i = 0; i < inputs; ++i) {
            coins.push_back(makeUTXO(100000000, std::string(63, 'a') + std::to_string(i), 0));
        }
        const uint64_t total = inputs * 100000000;
        for (const uint64_t fee_rate : {1, 7}) {
            const auto fee_for = [&](size_t outputs) {
                return UnsignedTxBuilder::CalculateFee(UnsignedTxBuilder::EstimateTransactionSize(inputs, outputs), fee_rate);
            };
            BuildOptions options;
            options.fee_rate = fee_rate;
            options.change_address = address;
            for (const uint64_t left : {0, 1, 43, 139, 545, 546, 547, 1000, 5000000}) {
                const auto built = UnsignedTxBuilder::Build(coins, {TxOutputRequest(address, total - fee_for(1) - left)}, options);
                ASSERT_TRUE(built.success);
                uint64_t paid = 0;
                for (const auto& output : built.unsigned_tx.tx.vout) paid += output.value.GetUna();
                ASSERT_EQ(static_cast<uint64_t>(built.unsigned_tx.fee), total - paid);
                ASSERT_TRUE(static_cast<uint64_t>(built.unsigned_tx.fee) >= fee_for(built.unsigned_tx.tx.vout.size()));
                ASSERT_TRUE(left >= 546 || built.unsigned_tx.tx.vout.size() == 1);
            }
        }
    }
}

// Coins of different values, the first of them quantum-safe.
static std::vector<CanonicalWalletUTXO> many_coins(size_t count, size_t quantum_safe) {
    std::vector<CanonicalWalletUTXO> coins;
    for (size_t i = 0; i < count; ++i) {
        const auto digits = std::to_string(i);
        coins.push_back(makeUTXO(200000 + (i % 7) * 12345678, std::string(64 - digits.size(), 'a') + digits, 0));
        if (i < quantum_safe) {
            coins.back().spk.assign(34, 0x20);
            coins.back().spk[0] = 0x53;
        }
    }
    return coins;
}
static bool quantum_safe_coin(const CanonicalWalletUTXO& coin) { return coin.spk.size() == 34 && coin.spk[0] == 0x53; }
static SendMaxPolicy::Coins as_the_app_sees(const std::vector<CanonicalWalletUTXO>& coins) {
    SendMaxPolicy::Coins result;
    for (const auto& coin : coins) (quantum_safe_coin(coin) ? result.quantumSafe : result.taproot).push_back(coin.value.GetUna());
    return result;
}
static uint64_t total_of(const std::vector<CanonicalWalletUTXO>& coins) {
    uint64_t total = 0;
    for (const auto& coin : coins) total += coin.value.GetUna();
    return total;
}
static size_t bytes_of(const std::vector<CanonicalWalletUTXO>& coins) {
    return CoinSelector::EstimateSerializedSize(coins.size(), 2, std::count_if(coins.begin(), coins.end(), quantum_safe_coin));
}

void test_the_app_offers_the_whole_balance() {
    // "Max" in the desktop wallet: the node must be able to make this payment.
    const std::string address = "din1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqz5z3qg";
    for (const size_t inputs : {1, 2, 3, 4, 5, 17, 100, 255, 256, 257, 501, 900}) {
        for (const size_t quantum_safe : {size_t(0), size_t(1), inputs / 2, inputs}) {
            if (quantum_safe > 18 || quantum_safe * 50 + inputs > 924) continue; // Too many for one payment: the next test.
            const auto coins = many_coins(inputs, quantum_safe);
            for (const double rate : {1.0, 1.2, 7.0, 30.0}) {
                const auto whole_rate = static_cast<uint64_t>(std::ceil(rate));
                const auto offer = SendMaxPolicy::offer(as_the_app_sees(coins), rate);
                ASSERT_TRUE(offer.all);
                ASSERT_EQ(total_of(coins) - static_cast<uint64_t>(offer.una), UnsignedTxBuilder::CalculateFee(
                    UnsignedTxBuilder::EstimateTransactionSize(inputs, 2, quantum_safe), whole_rate));
                const auto chosen = CoinSelector::SelectCoins(coins, offer.una, whole_rate, 2);
                ASSERT_TRUE(chosen.success);
                ASSERT_EQ(chosen.selected_coins.size(), inputs);
                BuildOptions options;
                options.fee_rate = whole_rate;
                options.change_address = address;
                const auto built = UnsignedTxBuilder::Build(chosen.selected_coins,
                    {TxOutputRequest(address, static_cast<uint64_t>(offer.una))}, options);
                ASSERT_TRUE(built.success);
                ASSERT_EQ(built.unsigned_tx.tx.vout.size(), size_t(1));
            }
        }
    }
}

void test_a_payment_never_takes_more_coins_than_fit() {
    // A block with a larger transaction is invalid, so such a payment would
    // wait for good and keep its coins.
    struct Case { size_t count, quantum_safe, fit_taproot, fit_quantum_safe; };
    // The coins of both kinds have the same values. So the last case takes no
    // quantum-safe one: each needs the room of about 50 Taproot coins.
    for (const Case c : {Case{925, 0, 924, 0}, Case{4000, 0, 924, 0}, Case{19, 19, 0, 18}, Case{300, 300, 0, 18}, Case{2000, 40, 924, 0}}) {
        const auto coins = many_coins(c.count, c.quantum_safe);
        const auto fitting = CoinSelector::MostThatFits(coins, 1, 2);
        const size_t safe = std::count_if(fitting.begin(), fitting.end(), quantum_safe_coin);
        ASSERT_EQ(safe, c.fit_quantum_safe);
        ASSERT_EQ(fitting.size() - safe, c.fit_taproot);
        ASSERT_TRUE(bytes_of(fitting) <= CoinSelector::MAX_PAYMENT_BYTES);
        for (const double rate : {1.0, 30.0}) {
            const auto offer = SendMaxPolicy::offer(as_the_app_sees(coins), rate);
            ASSERT_TRUE(!offer.all);
            const auto whole_rate = static_cast<uint64_t>(rate);
            ASSERT_EQ(total_of(fitting) - static_cast<uint64_t>(offer.una), CoinSelector::CalculateFee(
                CoinSelector::EstimateTransactionSize(fitting.size(), 2, safe), whole_rate));
            // The node can pay what the app offers, in one transaction, and not one more.
            const auto most = CoinSelector::SelectCoins(coins, offer.una, whole_rate, 2);
            ASSERT_TRUE(most.success);
            ASSERT_TRUE(bytes_of(most.selected_coins) <= CoinSelector::MAX_PAYMENT_BYTES);
            const auto more = CoinSelector::SelectCoins(coins, offer.una + 1, whole_rate, 2);
            ASSERT_TRUE(!more.success);
            const auto whole = std::to_string(offer.una / 100000000), part = std::to_string(offer.una % 100000000);
            ASSERT_TRUE(more.error.find(" " + whole + "." + std::string(8 - part.size(), '0') + part + " DIN") != std::string::npos);
        }
    }
    // One large quantum-safe coin is worth more than the 50 small ones it displaces.
    auto coins = many_coins(1000, 1);
    coins[0].value = AmountUna::Una(100000000000);
    const auto fitting = CoinSelector::MostThatFits(coins, 1, 2);
    ASSERT_EQ(std::count_if(fitting.begin(), fitting.end(), quantum_safe_coin), 1);
    const auto offer = SendMaxPolicy::offer(as_the_app_sees(coins), 1.0);
    ASSERT_EQ(total_of(fitting) - static_cast<uint64_t>(offer.una), CoinSelector::CalculateFee(
        CoinSelector::EstimateTransactionSize(fitting.size(), 2, 1), 1));
    // With many small coins a payment takes larger ones where those are needed to fit.
    coins = many_coins(3000, 0);
    for (size_t i = 0; i < coins.size(); ++i) coins[i].value = AmountUna::Una(i < 2990 ? 1000 : 100000000);
    const auto paid = CoinSelector::SelectCoins(coins, 250000000, 1, 2);
    ASSERT_TRUE(paid.success);
    ASSERT_TRUE(bytes_of(paid.selected_coins) <= CoinSelector::MAX_PAYMENT_BYTES);
}

// COUNT coins of the same value.
static std::vector<CanonicalWalletUTXO> equal_coins(size_t count, uint64_t value, bool quantum_safe, size_t first) {
    auto coins = many_coins(first + count, quantum_safe ? first + count : 0);
    coins.erase(coins.begin(), coins.begin() + static_cast<std::ptrdiff_t>(first));
    for (auto& coin : coins) coin.value = AmountUna::Una(value);
    return coins;
}

void test_coins_not_worth_their_fee_stay_out() {
    struct Case { size_t large; uint64_t value; size_t tiny; uint64_t tiny_value; bool quantum_safe; uint64_t rate, pay; };
    for (const Case c : {Case{1, 2000000, 2000, 600, false, 20, 1000000}, Case{900, 100000000, 1000, 600, false, 20, 100000000},
                         Case{10, 100000000, 40, 1000, true, 4, 100000000}, Case{3, 100000000, 5, 1150, false, 20, 250000000}}) {
        const auto large = equal_coins(c.large, c.value, c.quantum_safe, 0);
        auto coins = equal_coins(c.tiny, c.tiny_value, c.quantum_safe, c.large);
        coins.insert(coins.end(), large.begin(), large.end());
        const uint64_t most = c.large * c.value - CoinSelector::CalculateFee(
            CoinSelector::EstimateTransactionSize(c.large, 2, c.quantum_safe ? c.large : 0), c.rate);
        const auto offer = SendMaxPolicy::offer(as_the_app_sees(coins), static_cast<double>(c.rate));
        ASSERT_TRUE(offer.all);
        ASSERT_EQ(static_cast<uint64_t>(offer.una), most);
        for (const uint64_t amount : {c.pay, most}) {
            const auto chosen = CoinSelector::SelectCoins(coins, amount, c.rate, 2);
            ASSERT_TRUE(chosen.success);
            for (const auto& coin : chosen.selected_coins) ASSERT_EQ(coin.value.GetUna(), c.value);
        }
        ASSERT_TRUE(!CoinSelector::SelectCoins(coins, most + 1, c.rate, 2).success);
        // At the lowest rate a small Taproot coin is worth its fee.
        if (!c.quantum_safe) ASSERT_TRUE(SendMaxPolicy::offer(as_the_app_sees(coins), 1.0).una > static_cast<int64_t>(most));
    }
    const auto none = CoinSelector::SelectCoins(equal_coins(2000, 1150, false, 0), 600, 20, 2);
    ASSERT_TRUE(!none.success);
    ASSERT_EQ(none.error.rfind("Insufficient funds", 0), size_t(0));
    ASSERT_EQ(SendMaxPolicy::offer(as_the_app_sees(equal_coins(2000, 1150, false, 0)), 20.0).una, 0);
    // As many as fit bring less than the payment's own fee: there is no part to offer.
    const auto poor = CoinSelector::SelectCoins(equal_coins(3000, 576, false, 0), 600, 10, 2);
    ASSERT_TRUE(!poor.success);
    ASSERT_EQ(poor.error.rfind("Insufficient funds", 0), size_t(0));

    // Large quantum-safe coins, and room left that Taproot coins fill only when they are worth it.
    auto mixed = equal_coins(18, 100000000, true, 0);
    const auto filler = equal_coins(100, 900, false, 18);
    mixed.insert(mixed.end(), filler.begin(), filler.end());
    ASSERT_EQ(CoinSelector::MostThatFits(mixed, 1, 2).size(), size_t(48));
    // A quantum-safe coin takes the room of 50 Taproot coins. These are worth more,
    // but at a high fee rate they leave less after their fee.
    auto swapped = equal_coins(924, 2400, false, 1);
    swapped.push_back(equal_coins(1, 100000, true, 0)[0]);
    for (const uint64_t rate : {1, 40}) {
        const auto best = CoinSelector::MostThatFits(swapped, rate, 2);
        const size_t safe = std::count_if(best.begin(), best.end(), quantum_safe_coin);
        ASSERT_EQ(safe, size_t(rate == 40 ? 1 : 0));
        const auto offer = SendMaxPolicy::offer(as_the_app_sees(swapped), static_cast<double>(rate));
        ASSERT_EQ(total_of(best) - static_cast<uint64_t>(offer.una), CoinSelector::CalculateFee(
            CoinSelector::EstimateTransactionSize(best.size(), 2, safe), rate));
    }
}

void test_a_large_choice_is_replaced_by_few_coins() {
    // The smallest coins come first. Too many of them for one payment: then it
    // takes the largest ones, and only as many as it needs.
    auto coins = equal_coins(3000, 10000, false, 0);
    const auto large = equal_coins(10, 100000000, false, 3000);
    coins.insert(coins.end(), large.begin(), large.end());
    const auto chosen = CoinSelector::SelectCoins(coins, 150000000, 10, 2);
    ASSERT_TRUE(chosen.success);
    ASSERT_EQ(chosen.selected_coins.size(), size_t(2));
    ASSERT_EQ(chosen.fee, CoinSelector::CalculateFee(CoinSelector::EstimateTransactionSize(2, 2), 10));
    ASSERT_EQ(chosen.total_value, 150000000 + chosen.fee + chosen.change_amount);
}

void test_a_payment_to_several_is_kept_below_the_limit() {
    const auto file = std::filesystem::temp_directory_path() / ("dinero-pipeline-index-" + std::to_string(std::random_device{}()));
    {
        UTXOIndex index(file.string());
        TransactionBuilder builder(&index);
        const std::string address = "din1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqz5z3qg";
        const auto pay = [&](size_t coins, bool quantum_safe) {
            TransactionBuilder::BuildOptions options;
            options.change_address = address;
            options.fee_rate = 60;
            options.candidate_utxos = equal_coins(coins, 100000000, quantum_safe, 0);
            // All coins are needed, and the rest pays the fee and some change.
            return builder.PreviewTransaction({{address, static_cast<int64_t>(coins * 100000000 - 50000000)}}, options);
        };
        // 933 Taproot coins and two outputs are 99,931 bytes, 934 are 100,038.
        for (const auto& [coins, quantum_safe, fits] : {std::tuple{933, false, true}, {934, false, false}, {18, true, true}, {19, true, false}}) {
            const auto built = pay(coins, quantum_safe);
            ASSERT_EQ(built.success, fits);
            ASSERT_EQ(built.selected_utxos.size(), size_t(coins));
            ASSERT_EQ(built.transaction.vout.size(), size_t(2));
            if (!fits) ASSERT_EQ(built.error.rfind("Too many coins or recipients for one payment. Nothing was sent.", 0), size_t(0));
        }
    }
    std::filesystem::remove_all(file);
}

void test_the_chosen_coins_cover_their_own_fee() {
    // Every further coin raises the fee, here by almost its own value.
    for (const size_t count : {40, 300, 600}) {
        std::vector<CanonicalWalletUTXO> coins = many_coins(count, 0);
        for (auto& coin : coins) coin.value = AmountUna::Una(700);
        for (uint64_t target = 1000; target < 700 * count; target += 700) {
            const auto chosen = CoinSelector::SelectCoins(coins, target, 10, 2);
            if (!chosen.success) continue;
            ASSERT_EQ(chosen.total_value, total_of(chosen.selected_coins));
            ASSERT_TRUE(chosen.fee >= CoinSelector::CalculateFee(CoinSelector::EstimateTransactionSize(chosen.selected_coins.size(), 2), 10));
            ASSERT_EQ(chosen.total_value, target + chosen.fee + chosen.change_amount);
        }
    }
    // A sum that matches the fee of one coin exactly is not enough for two.
    auto coins = many_coins(3, 0);
    coins[0].value = AmountUna::Una(60000);
    coins[1].value = AmountUna::Una(40000);
    coins[2].value = AmountUna::Una(500000);
    const uint64_t fee = CoinSelector::CalculateFee(CoinSelector::EstimateTransactionSize(1, 2), 5);
    const auto chosen = CoinSelector::SelectCoins(coins, 100000 - fee, 5, 2);
    ASSERT_TRUE(chosen.success);
    ASSERT_EQ(chosen.total_value, 100000 - fee + chosen.fee + chosen.change_amount);
}

void test_the_size_estimate_covers_the_signed_payment() {
    // At the lowest fee rate the node refuses a payment that is one byte short.
    for (const size_t inputs : {1, 2, 252, 253, 254, 500, 924}) {
        for (const size_t outputs : {1, 2, 252, 253}) {
            Transaction tx;
            tx.version = 2;
            tx.witness_version = 1;
            for (size_t i = 0; i < inputs; ++i) {
                tx.vin.emplace_back();
                tx.vin.back().witness = {std::vector<uint8_t>(64, 7)};
            }
            for (size_t i = 0; i < outputs; ++i) tx.vout.emplace_back(AmountUna::Una(1000), std::vector<uint8_t>(34, 0x51));
            const size_t size = tx.GetVirtualSize(), estimate = CoinSelector::EstimateTransactionSize(inputs, outputs);
            ASSERT_TRUE(size <= estimate && estimate <= size + 1);
            ASSERT_TRUE(tx.GetSize() <= CoinSelector::EstimateSerializedSize(inputs, outputs, 0));
        }
    }
}

TEST(unsigned_builder_fee_calculation_matches_coin_selector) {
    // Fee calculation should be consistent
    size_t tx_size = 250;
    uint64_t fee_rate = 5;

    uint64_t builder_fee = UnsignedTxBuilder::CalculateFee(tx_size, fee_rate);
    uint64_t selector_fee = CoinSelector::CalculateFee(tx_size, fee_rate);

    ASSERT_EQ(builder_fee, selector_fee);
    ASSERT_EQ(builder_fee, 1250);  // 250 × 5
}

// ═══════════════════════════════════════════════════════════════════════════
// E. ARCHITECTURAL INVARIANTS
// ═══════════════════════════════════════════════════════════════════════════

TEST(dust_threshold_consistency) {
    // Dust threshold should be consistent across components
    ASSERT_EQ(CoinSelector::DUST_THRESHOLD, UnsignedTxBuilder::DUST_THRESHOLD);
    ASSERT_EQ(CoinSelector::DUST_THRESHOLD, 546);  // Standard P2WPKH dust
}

TEST(rbf_sequence_constants) {
    // RBF sequence values should be correct
    ASSERT_EQ(UnsignedTxBuilder::RBF_SEQUENCE, 0xfffffffd);
    ASSERT_EQ(UnsignedTxBuilder::DEFAULT_SEQUENCE, 0xfffffffe);

    // RBF sequence must be < DEFAULT_SEQUENCE
    ASSERT_TRUE(UnsignedTxBuilder::RBF_SEQUENCE < UnsignedTxBuilder::DEFAULT_SEQUENCE);

    // RBF sequence must signal replaceability (BIP125)
    ASSERT_TRUE(UnsignedTxBuilder::RBF_SEQUENCE < 0xfffffffe);
}

// ═══════════════════════════════════════════════════════════════════════════
// Main
// ═══════════════════════════════════════════════════════════════════════════

int main() {
    std::cout << "\n═══════════════════════════════════════════════════════════" << std::endl;
    std::cout << "Wallet Pipeline Tests (v0.12.0)" << std::endl;
    std::cout << "═══════════════════════════════════════════════════════════\n" << std::endl;

    std::cout << "📊 Coverage:\n"
              << "  A. Coin Selection (success, insufficient funds, dust)\n"
              << "  B. Transaction Sizing (estimation, fee calculation)\n"
              << "  C. Batch Payments (total calculation, empty check)\n"
              << "  D. Builder Consistency (size/fee formulas match)\n"
              << "  E. Architectural Invariants (dust threshold, RBF constants)\n" << std::endl;

    // Tests run via static initialization, but for these
    std::cout << "Running: unsigned_builder_fee_is_what_the_outputs_leave..." << std::flush;
    test_unsigned_builder_fee_is_what_the_outputs_leave();
    std::cout << " ✅" << std::endl;
    std::cout << "Running: the_app_offers_the_whole_balance..." << std::flush;
    test_the_app_offers_the_whole_balance();
    std::cout << " ✅" << std::endl;
    std::cout << "Running: a_payment_never_takes_more_coins_than_fit..." << std::flush;
    test_a_payment_never_takes_more_coins_than_fit();
    std::cout << " ✅" << std::endl;
    std::cout << "Running: coins_not_worth_their_fee_stay_out..." << std::flush;
    test_coins_not_worth_their_fee_stay_out();
    std::cout << " ✅" << std::endl;
    std::cout << "Running: a_large_choice_is_replaced_by_few_coins..." << std::flush;
    test_a_large_choice_is_replaced_by_few_coins();
    std::cout << " ✅" << std::endl;
    std::cout << "Running: a_payment_to_several_is_kept_below_the_limit..." << std::flush;
    test_a_payment_to_several_is_kept_below_the_limit();
    std::cout << " ✅" << std::endl;
    std::cout << "Running: the_size_estimate_covers_the_signed_payment..." << std::flush;
    test_the_size_estimate_covers_the_signed_payment();
    std::cout << " ✅" << std::endl;
    std::cout << "Running: the_chosen_coins_cover_their_own_fee..." << std::flush;
    test_the_chosen_coins_cover_their_own_fee();
    std::cout << " ✅" << std::endl;

    std::cout << "\n✅ All wallet pipeline tests passed!" << std::endl;
    std::cout << "═══════════════════════════════════════════════════════════\n" << std::endl;

    return 0;
}
