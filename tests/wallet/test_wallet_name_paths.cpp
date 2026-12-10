// Wallet names with non-English letters are UTF-8 (canonicalWalletName). Every
// file named after a wallet must be found under that name whatever the
// process's code page: SQLite opens narrow paths as UTF-8, and so must every
// std::filesystem path built from a name. On Windows this test runs WITHOUT
// the UTF-8 code page manifest (cmake/dinero_utf8.manifest is attached to
// shipped programs only, and older Windows ignores it), so a narrow-string
// path there would be read in the ANSI code page and name another file.

#include "wallet/wallet_manager.h"
#include "wallet/wallet_paths.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sqlite3.h>
#include <random>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace {

// A name inside Windows-1252 and one outside every single-byte code page.
const std::vector<std::string> kNames = {"\xC5\xA0tednja",                         // Štednja
                                         "\xE5\xB1\xB1\xE7\x94\xB0 \xE8\xA1\xA8"}; // 山田 表

fs::path TempRoot(const std::string& tag) {
    std::random_device rd;
    const auto root = fs::temp_directory_path() / (tag + std::to_string(rd()));
    fs::create_directories(root);
    return root;
}

// The wallet file of `name`, built without the code under test.
fs::path WalletFile(const fs::path& data, const std::string& name) {
    const std::string file = "wallet_" + name + ".db";
    return data / "wallets" / fs::path(std::u8string(reinterpret_cast<const char8_t*>(file.data()), file.size()));
}

TEST(WalletNamePaths, RunsInTheAnsiCodePageOnWindows) {
#ifdef _WIN32
    ASSERT_NE(GetACP(), static_cast<UINT>(CP_UTF8))
        << "this test must run without the UTF-8 code page manifest";
#endif
}

TEST(WalletNamePaths, Utf8RoundTrip) {
    for (const auto& name : kNames) {
        const auto path = dinero::wallet::Utf8Path("wallet_" + name + ".db");
        EXPECT_EQ(path, fs::path(std::u8string(reinterpret_cast<const char8_t*>(("wallet_" + name + ".db").data()),
                                               ("wallet_" + name + ".db").size())));
        EXPECT_EQ(dinero::wallet::Utf8String(path), "wallet_" + name + ".db");
    }
}

// Created, found under its own name, still registered and opened after a
// restart (which re-runs the registry cleanup of rows left by the old name
// rule: a row whose file it cannot see is removed).
TEST(WalletNamePaths, WalletsReopenUnderTheirNamesAfterARestart) {
    const auto root = TempRoot("din_wallet_name_paths_");
    {
        dinero::WalletManager wallet(root);
        for (const auto& name : kNames)
            wallet.createFromGeneratedBip39(name, dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
        for (const auto& name : kNames) {
            EXPECT_TRUE(fs::exists(WalletFile(root, name))) << "no wallet file under the name as typed";
            EXPECT_TRUE(wallet.exists(name));
        }
    }
    {
        dinero::WalletManager wallet(root);  // a restart
        for (const auto& name : kNames) {
            EXPECT_TRUE(wallet.exists(name)) << "the registry row did not survive a restart";
            ASSERT_NO_THROW(wallet.open(name));
            EXPECT_EQ(wallet.current(), name);
            EXPECT_TRUE(fs::exists(WalletFile(root, name)));
        }
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// Renamed from one non-English name to another, its files move with it and
// it reopens under the new name after a restart.
TEST(WalletNamePaths, RenamedWalletsReopenUnderTheNewName) {
    const auto root = TempRoot("din_wallet_name_rename_");
    const std::string from = kNames[0];
    const std::string to = "\xE8\xB2\xAF\xE9\x87\x91 \xC4\x8Cuva";  // 貯金 Čuva
    {
        dinero::WalletManager wallet(root);
        wallet.createFromGeneratedBip39(from, dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
        wallet.createFromGeneratedBip39("other", dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
        wallet.open("other");
        ASSERT_NO_THROW(wallet.rename(from, to));
        EXPECT_FALSE(fs::exists(WalletFile(root, from)));
        EXPECT_TRUE(fs::exists(WalletFile(root, to))) << "the wallet file did not move to the new name";
    }
    {
        dinero::WalletManager wallet(root);
        EXPECT_FALSE(wallet.exists(from));
        EXPECT_TRUE(wallet.exists(to));
        ASSERT_NO_THROW(wallet.open(to));
        EXPECT_EQ(wallet.current(), to);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// A registry row whose path is not valid UTF-8 (written by an older build in
// the ANSI code page) cannot be checked: it is kept, and the registry still
// opens. The startup cleanup of rows left by the old name rule looks at
// such a row when its name is one the old rule changes ("Štednja" ->
// "tednja") and the old-rule row has its wallet file.
TEST(WalletNamePaths, RegistryRowWithAPathThatIsNotUtf8IsKept) {
    const auto root = TempRoot("din_wallet_name_badpath_");
    {
        dinero::WalletManager wallet(root);
        wallet.createFromGeneratedBip39("tednja", dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
    }
    {
        sqlite3* registry = nullptr;
        ASSERT_EQ(sqlite3_open(dinero::wallet::Utf8String(root / "wallet_registry.db").c_str(), &registry), SQLITE_OK);
        sqlite3_stmt* insert = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(registry, "INSERT INTO wallets(name, path) VALUES(?, ?)", -1, &insert, nullptr),
                  SQLITE_OK);
        const std::string name = kNames[0];                     // Štednja
        const std::string path = "C:\\old\\wallet_\x8Atednja.db";  // Š in Windows-1252, not UTF-8
        sqlite3_bind_text(insert, 1, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert, 2, path.c_str(), static_cast<int>(path.size()), SQLITE_TRANSIENT);
        EXPECT_EQ(sqlite3_step(insert), SQLITE_DONE);
        sqlite3_finalize(insert);
        sqlite3_close(registry);
    }
    {
        std::unique_ptr<dinero::WalletManager> wallet;
        ASSERT_NO_THROW(wallet = std::make_unique<dinero::WalletManager>(root)) << "the registry did not open";
        EXPECT_TRUE(wallet->exists("tednja"));
#ifdef _WIN32
        // There the path cannot be read as UTF-8, so it cannot be checked.
        // (Elsewhere it is plain bytes naming no file, and the row goes.)
        EXPECT_TRUE(wallet->exists(kNames[0])) << "a row that cannot be checked was removed";
#endif
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// Deleted, its wallet file is gone and its P2MR store is set aside under
// wallets/leftover/, not left behind under its name.
TEST(WalletNamePaths, DeletedWalletsSetTheirStoresAside) {
    const auto root = TempRoot("din_wallet_name_delete_");
    const std::string name = kNames[1];
    const std::string store = "v7_p2mr_" + name + ".sqlite";
    const auto store_path = root / "wallets" / fs::path(std::u8string(reinterpret_cast<const char8_t*>(store.data()), store.size()));
    {
        dinero::WalletManager wallet(root);
        wallet.createFromGeneratedBip39(name, dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
        wallet.createFromGeneratedBip39("other", dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
        wallet.open("other");
        { std::ofstream(store_path, std::ios::binary) << "p2mr keys"; }
        ASSERT_NO_THROW(wallet.remove(name));
        EXPECT_FALSE(wallet.exists(name));
        EXPECT_FALSE(fs::exists(WalletFile(root, name)));
        EXPECT_FALSE(fs::exists(store_path)) << "the P2MR store was left under the deleted wallet's name";
        size_t kept = 0;
        for (const auto& entry : fs::recursive_directory_iterator(root / "wallets" / "leftover"))
            kept += entry.path().filename() == store_path.filename() ? 1 : 0;
        EXPECT_EQ(kept, 1u);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// A restored wallet's P2MR master is issued only when its P2MR store holds
// nothing sealed under another master. The store is found under the
// wallet's name: one that cannot be read refuses issuance, it is not taken
// for "no store".
TEST(WalletNamePaths, RecoveredMasterSeesTheStoreUnderTheName) {
    const auto root = TempRoot("din_wallet_name_master_");
    const std::string name = kNames[1];
    const std::string store = "v7_p2mr_" + name + ".sqlite";
    const auto store_path = root / "wallets" / fs::path(std::u8string(reinterpret_cast<const char8_t*>(store.data()), store.size()));
    {
        dinero::WalletManager wallet(root);
        wallet.createFromBip39(name, "abandon abandon abandon abandon abandon abandon abandon abandon abandon "
                                     "abandon abandon about", "", false);
        wallet.open(name);
        ASSERT_TRUE(wallet.getSetting("wallet_recovered_pq_master_v1").empty());
        { std::ofstream(store_path, std::ios::binary) << "not a database"; }
        wallet.ensureRecoveredPqMaster();
        EXPECT_TRUE(wallet.getSetting("wallet_recovered_pq_master_v1").empty())
            << "a master was issued although the wallet's P2MR store could not be read";
        fs::remove(store_path);  // no store at all: the master is issued
        wallet.ensureRecoveredPqMaster();
        EXPECT_FALSE(wallet.getSetting("wallet_recovered_pq_master_v1").empty());
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// Unlocking authenticates every key in the wallet's P2MR store, found under
// the wallet's name. A store that cannot be read refuses the unlock; it is
// not taken for "no P2MR keys".
TEST(WalletNamePaths, UnlockSeesTheP2MRStoreUnderTheName) {
    const auto root = TempRoot("din_wallet_name_unlock_");
    const std::string name = kNames[1];
    const std::string store = "v7_p2mr_" + name + ".sqlite";
    const auto store_path = root / "wallets" / fs::path(std::u8string(reinterpret_cast<const char8_t*>(store.data()), store.size()));
    {
        dinero::WalletManager wallet(root);
        wallet.createFromGeneratedBip39(name, dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
        wallet.open(name);
        wallet.encryptWallet("unlock-name");
        ASSERT_TRUE(wallet.isWalletLocked());
        { std::ofstream(store_path, std::ios::binary) << "not a database"; }
        try {
            wallet.unlockWallet("unlock-name", 0);
            ADD_FAILURE() << "the wallet unlocked although its P2MR store could not be read";
        } catch (const std::exception& e) {
            EXPECT_NE(std::string(e.what()).find("PQ inventory storage invalid"), std::string::npos) << e.what();
        }
        fs::remove(store_path);  // no store at all: the unlock goes ahead
        ASSERT_NO_THROW(wallet.unlockWallet("unlock-name", 0));
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// Checking the wallet's P2MR inventory (before a P2MR address is used) reads
// the store under the wallet's name, the same way.
TEST(WalletNamePaths, P2MRInventorySeesTheStoreUnderTheName) {
    const auto root = TempRoot("din_wallet_name_inventory_");
    const std::string name = kNames[1];
    const std::string store = "v7_p2mr_" + name + ".sqlite";
    const auto store_path = root / "wallets" / fs::path(std::u8string(reinterpret_cast<const char8_t*>(store.data()), store.size()));
    {
        dinero::WalletManager wallet(root);
        wallet.createFromGeneratedBip39(name, dinero::WalletManager::GenerateBip39Identity(12, "bip39"), "bip39");
        wallet.open(name);
        { std::ofstream(store_path, std::ios::binary) << "not a database"; }
        {
            auto lease = wallet.AcquireDatabaseLease();
            ASSERT_TRUE(lease);
            auto seed = lease->CopyRecoverySeed(lease->Session());
            ASSERT_TRUE(seed);
            try {
                lease->AuthenticateP2MRInventory(*seed);
                ADD_FAILURE() << "the P2MR inventory passed although its store could not be read";
            } catch (const std::exception& e) {
                EXPECT_NE(std::string(e.what()).find("Recovery PQ storage invalid"), std::string::npos) << e.what();
            }
        }
        fs::remove(store_path);  // no store at all: nothing to check
        auto lease = wallet.AcquireDatabaseLease();
        auto seed = lease->CopyRecoverySeed(lease->Session());
        ASSERT_NO_THROW(lease->AuthenticateP2MRInventory(*seed));
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

}  // namespace
