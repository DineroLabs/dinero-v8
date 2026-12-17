#pragma once
// The stores a wallet keeps next to wallets/wallet_<name>.db (its
// post-quantum key store and its shielded note store, with SQLite side
// files, and the copies a node keeps when it trims the wallet to its chain),
// and moving them aside to wallets/leftover/ all or nothing.

#include <algorithm>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace dinero::wallet {

// A node that removes records its chain does not contain first writes, beside
// the wallet, a full copy from before ("wallet_<name>.db.backup-before-set-
// aside-<16 hex>.sqlite") and a list of what it removed ("wallet_<name>.db.
// recovery-set-aside-<16 hex>[-N].jsonl"); a crash can leave either with
// ".tmp" appended. Exactly those names, nothing close to them.
inline bool IsSetAsideCompanion(const std::string& file_name) {
    std::string name = file_name;
    const auto ends_with = [&](const std::string& tail) {
        return name.size() > tail.size() && name.compare(name.size() - tail.size(), tail.size(), tail) == 0;
    };
    const auto drop = [&](const std::string& tail) { name.resize(name.size() - tail.size()); };
    if (ends_with(".tmp")) drop(".tmp");
    bool list = false;
    if (ends_with(".sqlite")) drop(".sqlite");
    else if (ends_with(".jsonl")) { drop(".jsonl"); list = true; }
    else return false;
    if (list) {
        // An optional "-N" (N = 2, 3, ...) after the 16 hex digits.
        const auto dash = name.rfind('-');
        if (dash != std::string::npos && dash + 1 < name.size() && name.size() - dash - 1 <= 3 &&
            std::all_of(name.begin() + dash + 1, name.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }) &&
            name[dash + 1] != '0')
            name.resize(dash);
    }
    if (name.size() < 16) return false;
    const auto hex = name.substr(name.size() - 16);
    if (!std::all_of(hex.begin(), hex.end(), [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
        return false;
    name.resize(name.size() - 16);
    const std::string marker = list ? ".recovery-set-aside-" : ".backup-before-set-aside-";
    if (!ends_with(marker)) return false;
    drop(marker);
    const std::string head = "wallet_", tail = ".db";
    return name.size() > head.size() + tail.size() && name.rfind(head, 0) == 0 && ends_with(tail);
}

// The set-aside copies kept beside wallets/wallet_<name>.db that exist now
// (see IsSetAsideCompanion). Throws if the folder cannot be listed.
std::vector<std::filesystem::path> SetAsideCopiesOf(const std::filesystem::path& wallets_dir,
                                                    const std::string& name);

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

// Moves the wallet's stores that exist, and the set-aside copies kept beside
// wallets/wallet_<name>.db, into a new folder under
// wallets/leftover/. All or nothing: if a file cannot be moved, those already
// moved are put back and it throws.
WalletStoresAside MoveWalletStoresAside(const std::filesystem::path& wallets_dir, const std::string& name,
                                        const StoreRename& rename = {});

}  // namespace dinero::wallet
