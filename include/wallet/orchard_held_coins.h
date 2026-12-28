#pragma once
#include <set>
#include <string>
namespace dinero {
class WalletManager;
namespace wallet {
// The public coins ("txid:vout") that waiting deposits into private accounts
// hold; the wallet's list of public payments does not have them. Empty while
// the wallet is locked or its accounts cannot be read: signing checks the coins
// in any case.
[[nodiscard]] std::set<std::string> CoinsHeldByDeposits(WalletManager&) noexcept;
} // namespace wallet
} // namespace dinero
