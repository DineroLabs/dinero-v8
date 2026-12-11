#pragma once
#include "wallet/runtime_account_replay.h"
#include "wallet/wallet_manager.h"
#include <set>
namespace dinero::wallet {
struct DineroPayment {
    std::string address;
    uint64_t amount;
    std::vector<uint8_t> payout_script{}; // Present only for a reviewed transparent withdrawal.
};
struct DineroOwnedNote {
    uint64_t amount;
    uint32_t index, position;
    orchard::Hash nullifier;
    std::shared_ptr<const std::vector<uint8_t>> source;
};
struct DineroWalletView {
    std::string address;
    uint64_t balance = 0, selected = 0, fee = 0;
    uint32_t height = 0;
    orchard::Hash quote{};
    std::vector<ScannedOrchardNote> inputs;
    std::vector<orchard::Hash> leaves;
    std::vector<DineroOwnedNote> native_inputs;
    std::optional<DineroPayment> payment;
    std::set<orchard::Hash> confirmed;
};
// All observations come from the same selected, validated replay point.
DineroWalletView ReadDineroWallet(const RuntimeAccountReplay &, const OrchardAccountState &,
                                  uint32_t account, std::span<const uint8_t> seed, double relay_rate,
                                  std::optional<DineroPayment> payment = std::nullopt);
// Atomically retrieves or records the exact signed bytes before the host relays them.
std::vector<uint8_t> SignDineroWalletTransaction(WalletManager::DatabaseLease &,
                                                 std::span<const uint8_t> seed, orchard::SigningDomain,
                                                 uint32_t account, const orchard::Hash &requested,
                                                 const DineroWalletView &);
}
