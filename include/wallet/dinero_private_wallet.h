#pragma once
#include "wallet/runtime_account_replay.h"
#include "wallet/wallet_manager.h"
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
namespace dinero::wallet {
struct DineroPayment {
    std::string address;
    uint64_t amount;
    std::vector<uint8_t> payout_script{}; // Present only for a reviewed transparent withdrawal.
    std::array<uint8_t, 512> memo{};      // All zero means none. Private payments only.
};
// One output of the Dinero pool that the account can open.
struct DineroOwnedNote {
    uint64_t amount;
    uint32_t index, position, height;
    bool external; // Received on an address the account hands out, not its own change.
    orchard::Hash txid, nullifier;
    uint256 block;
    std::array<uint8_t, 43> recipient;
    std::array<uint8_t, 512> memo;
    RuntimeAccountReplay::DineroBlock place; // Where the replay keeps the block.
    uint32_t spent_height = 0;               // Zero while unspent.
};
// A transaction of the pool that the account itself made.
struct DineroOwnTransaction {
    enum class Kind { Update, Payment, Withdrawal };
    orchard::Hash txid;
    uint32_t height; // Zero while no block has it.
    Kind kind;
    uint64_t amount, fee; // The amount that left the account, or that was moved for an update.
};
// What the account has in the Dinero pool at one point of the wallet replay.
struct DineroPoolScan {
    RuntimeOutboxCursor cursor;
    std::vector<DineroOwnedNote> notes; // In chain order.
    std::vector<DineroOwnTransaction> transactions;
    std::vector<orchard::Hash> leaves;
    // The account's transactions in `pending`, which the caller took from the mempool.
    std::vector<DineroOwnTransaction> Pending(std::span<const uint8_t> key,
                                              std::span<const orchard::TransactionEnvelope> pending) const;
    uint64_t BalanceUna() const;

  private:
    friend std::shared_ptr<const DineroPoolScan> ScanDineroPool(const WalletManager &, uint64_t, uint32_t,
                                                               std::span<const uint8_t>,
                                                               const RuntimeAccountReplay &,
                                                               RuntimeOutboxCursor);
    void Connect(const OrchardBlockCandidate &, const RuntimeAccountReplay::DineroBlock &,
                 std::span<const uint8_t> key);
    void Disconnect(uint32_t height);
    size_t applied = 0; // How many of the replay's Dinero blocks are in here.
    std::vector<std::pair<uint32_t, size_t>> blocks; // Height, and the tree size before it.
    std::map<orchard::Hash, size_t> by_nullifier;
};
// The account's Dinero viewing key. Wiped on destruction.
struct DineroViewingKey {
    std::array<uint8_t, 96> bytes{};
    DineroViewingKey(std::span<const uint8_t> seed, uint32_t account);
    ~DineroViewingKey();
    DineroViewingKey(const DineroViewingKey &) = delete;
    DineroViewingKey &operator=(const DineroViewingKey &) = delete;
    std::string ReceiveAddress(uint8_t network, uint32_t index = 0) const;
    std::string Text(uint8_t network) const; // For an auditor: shows every payment, cannot spend.
};
// Scans up to `at`, starting from the previous result for the same account when the
// chain still contains it. Needs no wallet lease. Results stay in memory until the
// wallet is locked, closed or switched.
std::shared_ptr<const DineroPoolScan> ScanDineroPool(const WalletManager &, uint64_t session,
                                                     uint32_t account, std::span<const uint8_t> key,
                                                     const RuntimeAccountReplay &, RuntimeOutboxCursor at);
void ForgetDineroPoolScans();

// What the account still has in the old pool, and the transactions that move it.
struct DineroUpdatePlan {
    std::vector<ScannedOrchardNote> inputs; // The next transaction. Empty when nothing is left to move.
    uint64_t selected = 0, fee = 0;
    // All of them together. What cannot pay for its own move is too small.
    uint64_t receiving = 0, fees = 0, too_small = 0;
    uint32_t count = 0;
};
// `pending` are the nullifiers in the mempool; `next` is the height of the next block.
DineroUpdatePlan PlanDineroUpdates(const OrchardAccountState &, uint8_t network, uint32_t next,
                                   double relay_rate, const std::set<orchard::Hash> &pending);

struct DineroWalletView {
    std::string address, change;
    uint64_t selected = 0, fee = 0;
    uint32_t height = 0;
    orchard::Hash quote{};
    std::vector<DineroOwnedNote> native_inputs;
    std::vector<std::shared_ptr<const std::vector<uint8_t>>> sources; // One for each native input.
    std::shared_ptr<const DineroPoolScan> pool;
    std::optional<DineroPayment> payment;
    // In the new pool: free to spend now, held by a transaction that waits for a
    // block, and the most that one payment can carry after its fee.
    uint64_t available = 0, pending = 0, largest_payment = 0;
    DineroUpdatePlan updates;
};
// Reads what the account can do in the next block. All observations come from the
// same selected, validated replay point. `pending` are the nullifiers in the mempool,
// read before the replay was captured.
DineroWalletView ReadDineroWallet(const RuntimeAccountReplay &, const OrchardAccountState &,
                                  std::shared_ptr<const DineroPoolScan>, const DineroViewingKey &,
                                  double relay_rate, const std::set<orchard::Hash> &pending,
                                  std::optional<DineroPayment> payment = std::nullopt);
// The quote is not one that this wallet signed, and it no longer describes the next
// block. Nothing was signed or sent for it.
struct DineroQuoteChanged : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// Atomically retrieves or records the exact signed bytes before the host relays them.
std::vector<uint8_t> SignDineroWalletTransaction(WalletManager::DatabaseLease &,
                                                 std::span<const uint8_t> seed, orchard::SigningDomain,
                                                 uint32_t account, const orchard::Hash &requested,
                                                 const DineroWalletView &);
}
