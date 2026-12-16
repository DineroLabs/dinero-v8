// --repair-db scans and repairs wallet databases: wallets/wallet_<name>.db
// and nothing else. A node keeps, beside a wallet it trimmed to its chain, a
// full copy from before ("wallet_<name>.db.backup-before-set-aside-<16 hex>.
// sqlite") and a list of what it removed; SQLite keeps -wal/-shm beside each
// database. None of those is a wallet database, and a repair must never edit
// the copy kept to undo a recovery.

#include "daemon/db_repair.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

namespace {
int failures = 0;
void Check(bool ok, const std::string& what) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

// A wallet database with one address row whose address is NULL (a row the
// repair deletes).
void MakeWalletWithNullAddress(const fs::path& file) {
    sqlite3* db = nullptr;
    if (sqlite3_open(file.string().c_str(), &db) != SQLITE_OK) std::abort();
    const char* sql =
        "CREATE TABLE addresses(id INTEGER PRIMARY KEY, wallet_id INTEGER, address TEXT, label TEXT);"
        "INSERT INTO addresses(id, wallet_id, address, label) VALUES (1, 1, NULL, '');";
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) std::abort();
    sqlite3_close(db);
}

long long AddressRows(const fs::path& file) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(file.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) std::abort();
    sqlite3_stmt* q = nullptr;
    long long n = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM addresses", -1, &q, nullptr) == SQLITE_OK &&
        sqlite3_step(q) == SQLITE_ROW)
        n = sqlite3_column_int64(q, 0);
    sqlite3_finalize(q);
    sqlite3_close(db);
    return n;
}
}  // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / ("din_db_repair_wallets_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::remove_all(root);
    fs::create_directories(root);

    const fs::path wallet = root / "wallet_w.db";
    const fs::path backup = root / "wallet_w.db.backup-before-set-aside-0123456789abcdef.sqlite";
    const fs::path backup_tmp = root / "wallet_w.db.backup-before-set-aside-0123456789abcdef.sqlite.tmp";
    MakeWalletWithNullAddress(wallet);
    MakeWalletWithNullAddress(backup);
    MakeWalletWithNullAddress(backup_tmp);

    {
        dinero::repair::DatabaseRepair repair(root.string());
        const auto report = repair.scan();
        size_t address_issues = 0;
        for (const auto& issue : report.issues) {
            if (issue.table_name != "addresses") continue;
            ++address_issues;
            Check(issue.description.find("set-aside") == std::string::npos,
                  "an issue names a set-aside copy: " + issue.description);
        }
        Check(address_issues == 1, "one address issue (the wallet's), got " + std::to_string(address_issues));

        repair.repair(report, /*dry_run=*/false);
    }
    Check(AddressRows(wallet) == 0, "the wallet's NULL address row is repaired");
    Check(AddressRows(backup) == 1, "the copy kept from before a recovery is not edited");
    Check(AddressRows(backup_tmp) == 1, "an unfinished copy is not edited");

    fs::remove_all(root);
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "DbRepairWalletFiles OK\n";
    return 0;
}
