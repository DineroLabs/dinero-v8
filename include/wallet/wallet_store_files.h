#pragma once
// The stores a wallet keeps next to wallets/wallet_<name>.db (its
// post-quantum key store and its shielded note store, with SQLite side
// files), and moving them aside to wallets/leftover/ all or nothing.

#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace dinero::wallet {

// The rename used to move a file; replaceable so a test can make one fail.
using StoreRename = std::function<void(const std::filesystem::path& from, const std::filesystem::path& to,
                                       std::error_code& ec)>;

std::vector<std::filesystem::path> WalletStoreFiles(const std::filesystem::path& wallets_dir,
                                                    const std::string& name);

// The stores a move set aside: where each went, and the folder they are in.
struct WalletStoresAside {
    std::filesystem::path folder;
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> moved;  // from, to

    // Moves every file back to where it was and removes the folder; false if
    // any could not be moved back (it is then left in the folder, and logged).
    bool PutBack(const StoreRename& rename = {});
};

// Moves the wallet's stores that exist into a new folder under
// wallets/leftover/. All or nothing: if a file cannot be moved, those already
// moved are put back and it throws.
WalletStoresAside MoveWalletStoresAside(const std::filesystem::path& wallets_dir, const std::string& name,
                                        const StoreRename& rename = {});

}  // namespace dinero::wallet
