// Wallet adoption for old-snapshot recovery: file-level rules.
// Exits non-zero on the first failed check; no assert().
#include "daemon/wallet_adoption.h"

#include <sqlite3.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using namespace dinero::daemon;

namespace {
int g_checks = 0;
// SQLite takes UTF-8 file names; path::string() is the ANSI code page on Windows.
static std::string Utf8(const std::filesystem::path& file) { const auto u = file.u8string(); return std::string(u.begin(), u.end()); }
static std::filesystem::path Utf8Path(const std::string& text) { return std::filesystem::path(std::u8string(text.begin(), text.end())); }
#define CHECK(condition) do { ++g_checks; if (!(condition)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } } while (0)
#define CHECK_EQ(a, b) do { ++g_checks; if (!((a) == (b))) { \
    std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #a " == " #b " (" << (a) << " vs " << (b) << ")\n"; \
    std::exit(1); } } while (0)

constexpr uint64_t kSmallChain = 1 << 20;   // stands in for the full-chain requirement

void Sql(const fs::path& file, const std::string& statements) {
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(Utf8(file).c_str(), &db) == SQLITE_OK);
    char* error = nullptr;
    if (sqlite3_exec(db, statements.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        std::cerr << "fixture sql failed: " << (error ? error : "?") << "\n"; std::exit(1);
    }
    CHECK(sqlite3_close(db) == SQLITE_OK);
}
std::string Query(const fs::path& file, const std::string& query) {
    sqlite3* db = nullptr;
    CHECK(sqlite3_open_v2(Utf8(file).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    CHECK(sqlite3_prepare_v2(db, query.c_str(), -1, &statement, nullptr) == SQLITE_OK);
    std::string out;
    while (sqlite3_step(statement) == SQLITE_ROW) {
        for (int i = 0; i < sqlite3_column_count(statement); ++i) {
            const auto* text = sqlite3_column_text(statement, i);
            out += text ? reinterpret_cast<const char*>(text) : "NULL";
            out += '|';
        }
        out += '\n';
    }
    sqlite3_finalize(statement);
    sqlite3_close(db);
    return out;
}
// Every file under a folder with its exact bytes: the "source unchanged" proof.
std::map<std::string, std::string> Snapshot(const fs::path& root) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) { files[Utf8(entry.path().lexically_relative(root))] = "<dir-or-link>"; continue; }
        std::ifstream in(entry.path(), std::ios::binary);
        std::ostringstream bytes; bytes << in.rdbuf();
        files[Utf8(entry.path().lexically_relative(root))] = bytes.str();
    }
    return files;
}
struct Folder {
    fs::path path;
    explicit Folder(const std::string& label) {
        path = fs::temp_directory_path() / ("dinero-adoption-test-" + label + "-" + std::to_string(std::rand()));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~Folder() { std::error_code error; fs::remove_all(path, error); }
};
// An old data folder with two wallets. The registry is left in write-ahead-log
// mode with an un-checkpointed change, as a stopped node leaves it.
void MakeSource(const fs::path& root, bool second_wallet = true) {
    fs::create_directories(root / "wallets");
    fs::create_directories(root / "blockchain");
    std::ofstream(root / "blockchain" / "utxo") << "old index";
    const auto path = [&](const std::string& name) { return Utf8(root / "wallets" / ("wallet_" + name + ".db")); };
    std::string rows = "INSERT INTO wallets(id,name,path,encrypted) VALUES(3,'Savings','" + path("Savings") + "',1);";
    if (second_wallet) rows += "INSERT INTO wallets(id,name,path,encrypted) VALUES(7,'mining wallet','" + path("mining wallet") + "',0);";
    Sql(root / "wallet_registry.db",
        "PRAGMA journal_mode=WAL;"
        "CREATE TABLE wallets(id INTEGER PRIMARY KEY,name TEXT NOT NULL UNIQUE,path TEXT NOT NULL UNIQUE,"
        "network TEXT NOT NULL DEFAULT 'mainnet',encrypted INTEGER NOT NULL DEFAULT 0,fingerprint BLOB,"
        "created_at INTEGER NOT NULL DEFAULT 0,last_opened INTEGER);"
        "CREATE TABLE wallet_selection(singleton INTEGER PRIMARY KEY CHECK(singleton=1),wallet_id INTEGER NOT NULL);" +
        rows + "INSERT INTO wallet_selection VALUES(1,3);");
    Sql(root / "wallets" / "wallet_Savings.db", "CREATE TABLE keys(k TEXT);INSERT INTO keys VALUES('savings-seed');");
    Sql(root / "wallets" / "v7_p2mr_Savings.sqlite", "CREATE TABLE p2mr(a TEXT);INSERT INTO p2mr VALUES('pq-key');");
    // Older wallets also carry the retired shielded pool's note store.
    Sql(root / "wallets" / "shielded_notes_Savings.sqlite", "CREATE TABLE notes(n TEXT);INSERT INTO notes VALUES('old-note');");
    // The data-folder-wide seed store, and an imported descriptor wallet.
    fs::create_directories(root / "hd_wallet");
    std::ofstream(root / "hd_wallet" / "wallet_state.db", std::ios::binary) << "encrypted-folder-seed";
    std::ofstream(root / "wallets" / "descriptor_Imported.db", std::ios::binary) << "descriptor-wallet";
    if (second_wallet)
        Sql(root / "wallets" / "wallet_mining wallet.db",
            "PRAGMA journal_mode=WAL;CREATE TABLE keys(k TEXT);INSERT INTO keys VALUES('mining-seed');"
            // The registry row above says encrypted=0; the wallet file says 1.
            "CREATE TABLE encryption_metadata(id INTEGER PRIMARY KEY,encrypted INTEGER);"
            "INSERT INTO encryption_metadata VALUES(1,1);");
}
std::string Printed(const AdoptionReport& report, bool adopted) {
    std::ostringstream out; PrintAdoptionReport(out, report, adopted); return out.str();
}

void InspectChangesNothingAndListsWallets() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    const auto target = parent.path / "Dinero-full";
    const auto before = Snapshot(old_data.path);
    const auto report = InspectWalletAdoption(old_data.path, target, kSmallChain);
    CHECK_EQ(report.reason, std::string());
    CHECK_EQ(report.wallets.size(), size_t(2));
    CHECK_EQ(report.wallets[0].name, std::string("Savings"));
    CHECK(report.wallets[0].encrypted); CHECK(report.wallets[0].has_p2mr_store); CHECK(report.wallets[0].has_notes_store);
    CHECK_EQ(report.wallets[1].name, std::string("mining wallet"));
    // Locked, although its registry row says 0: the wallet file decides.
    CHECK(report.wallets[1].encrypted); CHECK(!report.wallets[1].has_p2mr_store); CHECK(!report.wallets[1].has_notes_store);
    CHECK(!report.target_has_chain); CHECK(!report.recovery_target); CHECK(!report.already_adopted);
    CHECK(report.has_hd_seed); CHECK_EQ(report.descriptor_files, size_t(1));
    CHECK(report.required_free_bytes > kSmallChain);
    CHECK(report.target_free_bytes > 0);          // measured on the nearest existing parent
    CHECK(!fs::exists(target));                   // inspection creates nothing
    CHECK(Snapshot(old_data.path) == before);     // and the old folder is untouched
    const auto text = Printed(report, false);
    CHECK_EQ(text.substr(0, text.find('\n')), std::string("adopt_wallets_status_version=1"));
    CHECK(text.find("result=ready\n") != std::string::npos);
    CHECK(text.find("\nhd_seed=1\n") != std::string::npos);
    CHECK(text.find("\ndescriptor_files=1\n") != std::string::npos);
    CHECK(text.find("wallet=7 locked=1 p2mr=0 notes=0 ") != std::string::npos);
    CHECK(text.find("wallet=3 locked=1 p2mr=1 notes=1 ") != std::string::npos);
    CHECK(text.find(" name=mining wallet\n") != std::string::npos);
}

void RebuildCoverageOnlyInTheNewWalletCopy() {
    for (const std::string column : {"runtime_native_v3_state_v1", "runtime_legacy_transparent_state_v1"}) {
        Folder old_data("src"), parent("dst");
        MakeSource(old_data.path);
        const auto target = parent.path / "copied";
        const fs::path file = "wallets/wallet_Savings.db";
        Sql(old_data.path / file,
            "PRAGMA journal_mode=WAL;"
            "CREATE TABLE wallet_meta(id INTEGER PRIMARY KEY," + column + " TEXT,runtime_delivery_id BLOB,"
            "runtime_ordinary_receipt BLOB,runtime_ordinary_invalid INTEGER);"
            "INSERT INTO wallet_meta VALUES(1,'complete',zeroblob(32),x'1234',0);");
        const auto before = Snapshot(old_data.path);
        const auto result = AdoptWallets(old_data.path, target, kSmallChain);
        CHECK_EQ(result.reason, std::string());
        CHECK(Snapshot(old_data.path) == before);
        CHECK_EQ(Query(target / file, "SELECT " + column + ",length(runtime_delivery_id),"
            "hex(runtime_ordinary_receipt),runtime_ordinary_invalid FROM wallet_meta"),
            std::string("pending|32|1234|0|\n"));
        // An idempotent re-open must not put a newly certified copy back in replay.
        Sql(target / file, "UPDATE wallet_meta SET " + column + "='complete';");
        CHECK(AdoptWallets(old_data.path, target, kSmallChain).already_adopted);
        CHECK_EQ(Query(target / file, "SELECT " + column + " FROM wallet_meta"), std::string("complete|\n"));
        CHECK(Snapshot(old_data.path) == before);
    }
}

void RefuseAmbiguousOrIndirectCoverageChanges() {
    for (const std::string extra : {
        "ALTER TABLE wallet_meta ADD COLUMN runtime_legacy_transparent_state_v1 TEXT;",
        "CREATE TRIGGER change_keys AFTER UPDATE ON wallet_meta BEGIN DELETE FROM keys; END;"}) {
        Folder old_data("src"), parent("dst");
        MakeSource(old_data.path);
        Sql(old_data.path / "wallets/wallet_Savings.db",
            "CREATE TABLE wallet_meta(id INTEGER PRIMARY KEY,runtime_native_v3_state_v1 TEXT);"
            "INSERT INTO wallet_meta VALUES(1,'complete');" + extra);
        const auto before = Snapshot(old_data.path);
        const auto target = parent.path / "copied";
        CHECK_EQ(AdoptWallets(old_data.path, target, kSmallChain).reason, std::string("verify_failed"));
        CHECK(!fs::exists(target / "wallet_registry.db"));
        CHECK(!fs::exists(target / "wallets"));
        CHECK(Snapshot(old_data.path) == before);
    }
}

void AdoptCopiesRewritesPathsAndLeavesTheOldFolderAlone() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    const auto target = parent.path / "Dinero-full";
    const auto before = Snapshot(old_data.path);
    const auto report = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK_EQ(report.reason, std::string());
    CHECK(report.recovery_target);
    CHECK(Snapshot(old_data.path) == before);
    CHECK_EQ(RecoveryTargetState(target), std::string("complete"));
    CHECK(!fs::exists(target / ".wallet-adoption-staging"));
    // Wallet contents arrived, including what was still in a write-ahead log.
    CHECK_EQ(Query(target / "wallets" / "wallet_Savings.db", "SELECT k FROM keys"), std::string("savings-seed|\n"));
    CHECK_EQ(Query(target / "wallets" / "wallet_mining wallet.db", "SELECT k FROM keys"), std::string("mining-seed|\n"));
    CHECK_EQ(Query(target / "wallets" / "v7_p2mr_Savings.sqlite", "SELECT a FROM p2mr"), std::string("pq-key|\n"));
    CHECK_EQ(Query(target / "wallets" / "shielded_notes_Savings.sqlite", "SELECT n FROM notes"), std::string("old-note|\n"));
    // The folder-wide seed and the descriptor wallet arrive byte for byte.
    const auto bytes = [](const fs::path& file) { std::ifstream in(file, std::ios::binary); std::ostringstream o; o << in.rdbuf(); return o.str(); };
    CHECK_EQ(bytes(target / "hd_wallet" / "wallet_state.db"), std::string("encrypted-folder-seed"));
    CHECK_EQ(bytes(target / "wallets" / "descriptor_Imported.db"), std::string("descriptor-wallet"));
    // Row ids, lock flags and the selection are kept; every path now names the copy.
    const auto savings = Utf8(fs::absolute(target).lexically_normal() / "wallets" / "wallet_Savings.db");
    const auto mining = Utf8(fs::absolute(target).lexically_normal() / "wallets" / "wallet_mining wallet.db");
    // The copied registry is left as it was apart from the paths.
    CHECK_EQ(Query(target / "wallet_registry.db", "SELECT id,name,path,encrypted FROM wallets ORDER BY id"),
             "3|Savings|" + savings + "|1|\n7|mining wallet|" + mining + "|0|\n");
    CHECK_EQ(Query(target / "wallet_registry.db", "SELECT wallet_id FROM wallet_selection"), std::string("3|\n"));
    CHECK(Query(target / "wallet_registry.db", "SELECT path FROM wallets").find(Utf8(old_data.path)) == std::string::npos);
    CHECK(Printed(report, true).find("result=adopted\n") != std::string::npos);

    // Again: nothing is copied twice, and another old folder is refused.
    const auto adopted = Snapshot(target);
    const auto again = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK_EQ(again.reason, std::string()); CHECK(again.already_adopted);
    CHECK(Snapshot(target) == adopted);
    CHECK(Printed(again, true).find("result=already_adopted\n") != std::string::npos);
    Folder other("other"); MakeSource(other.path);
    CHECK_EQ(AdoptWallets(other.path, target, kSmallChain).reason, std::string("target_other_source"));
    CHECK(Snapshot(target) == adopted);
}

void AnInterruptedCopyIsRedoneAndNeverLooksFinished() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    const auto target = parent.path / "Dinero-full";
    // What a copy that died half way leaves: the unfinished marker, a stray
    // staging folder and a partial wallet file.
    fs::create_directories(target / "wallets");
    fs::create_directories(target / ".wallet-adoption-staging" / "wallets");
    std::ofstream(target / "wallets" / "wallet_Savings.db") << "half a file";
    fs::create_directories(target / "hd_wallet");
    std::ofstream(target / "hd_wallet" / "wallet_state.db") << "half a seed";
    std::ofstream(target / kRecoveryTargetMarker)
        << "wallet_recovery_target_version=1\nstate=unfinished\nsource="
        << Utf8(fs::absolute(old_data.path).lexically_normal()) << "\n";
    CHECK_EQ(RecoveryTargetState(target), std::string("unfinished"));
    const auto inspected = InspectWalletAdoption(old_data.path, target, kSmallChain);
    CHECK_EQ(inspected.reason, std::string()); CHECK(inspected.recovery_target); CHECK(!inspected.already_adopted);
    const auto report = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK_EQ(report.reason, std::string());
    CHECK_EQ(RecoveryTargetState(target), std::string("complete"));
    CHECK_EQ(Query(target / "wallets" / "wallet_Savings.db", "SELECT k FROM keys"), std::string("savings-seed|\n"));
    { std::ifstream in(target / "hd_wallet" / "wallet_state.db", std::ios::binary); std::ostringstream o; o << in.rdbuf();
      CHECK_EQ(o.str(), std::string("encrypted-folder-seed")); }
    // Nothing that was in the new folder is deleted: what the earlier run (or
    // a person) left there is set aside inside the folder, byte for byte.
    { std::ifstream in(target / "wallet-files-set-aside-1" / "wallets" / "wallet_Savings.db", std::ios::binary);
      std::ostringstream o; o << in.rdbuf(); CHECK_EQ(o.str(), std::string("half a file")); }
    { std::ifstream in(target / "wallet-files-set-aside-1" / "hd_wallet" / "wallet_state.db", std::ios::binary);
      std::ostringstream o; o << in.rdbuf(); CHECK_EQ(o.str(), std::string("half a seed")); }
    CHECK(!fs::exists(target / ".wallet-adoption-staging"));
    // A marker file that cannot be read is treated as unfinished, never as absent.
    Folder torn("torn"); std::ofstream(torn.path / kRecoveryTargetMarker) << "garbage";
    CHECK_EQ(RecoveryTargetState(torn.path), std::string("unfinished"));
    Folder plain("plain"); CHECK_EQ(RecoveryTargetState(plain.path), std::string());
}

// A copy that fails part way (here: a wallet file that is not a database)
// leaves the new folder as it was: no marker, no staging folder, no partial
// copy. A folder that already had a chain can still be started.
void AFailedCopyLeavesTheNewFolderAsItWas() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    { std::ofstream bad(old_data.path / "wallets" / "wallet_Savings.db", std::ios::binary | std::ios::trunc);
      bad << "this is not a database, and never was one"; }
    // A brand-new folder.
    const auto fresh = parent.path / "fresh";
    CHECK_EQ(InspectWalletAdoption(old_data.path, fresh, kSmallChain).reason, std::string());
    const auto failed = AdoptWallets(old_data.path, fresh, kSmallChain);
    CHECK_EQ(failed.reason, std::string("verify_failed"));
    CHECK_EQ(RecoveryTargetState(fresh), std::string());
    CHECK(Snapshot(fresh).empty());
    // A folder that already has a chain.
    const auto synced = parent.path / "synced";
    fs::create_directories(synced / "blockchain" / "chaindb");
    std::ofstream(synced / "blockchain" / "chaindb" / "CURRENT") << "MANIFEST-000001\n";
    const auto before = Snapshot(synced);
    CHECK_EQ(AdoptWallets(old_data.path, synced, kSmallChain).reason, std::string("verify_failed"));
    CHECK_EQ(RecoveryTargetState(synced), std::string());
    CHECK(Snapshot(synced) == before);
    // A folder already marked unfinished stays unfinished (it must not start).
    const auto unfinished = parent.path / "unfinished";
    fs::create_directories(unfinished);
    std::ofstream(unfinished / kRecoveryTargetMarker)
        << "wallet_recovery_target_version=1\nstate=unfinished\nsource="
        << Utf8(fs::absolute(old_data.path).lexically_normal()) << "\n";
    CHECK_EQ(AdoptWallets(old_data.path, unfinished, kSmallChain).reason, std::string("verify_failed"));
    CHECK_EQ(RecoveryTargetState(unfinished), std::string("unfinished"));
    CHECK(!fs::exists(unfinished / ".wallet-adoption-staging"));
    // The old folder is untouched by all three attempts, and a good copy still works afterwards.
    Sql(old_data.path / "wallets" / "wallet_Savings.db.new", "CREATE TABLE keys(k TEXT);INSERT INTO keys VALUES('savings-seed');");
    fs::rename(old_data.path / "wallets" / "wallet_Savings.db.new", old_data.path / "wallets" / "wallet_Savings.db");
    CHECK_EQ(AdoptWallets(old_data.path, fresh, kSmallChain).reason, std::string());
    CHECK_EQ(RecoveryTargetState(fresh), std::string("complete"));
}

void RefusalsHappenBeforeAnythingIsWritten() {
    const auto refused = [](const fs::path& source, const fs::path& target, const char* reason) {
        const bool target_existed = fs::exists(target);
        const auto before = target_existed ? Snapshot(target) : std::map<std::string, std::string>{};
        const auto source_before = fs::exists(source) ? Snapshot(source) : std::map<std::string, std::string>{};
        CHECK_EQ(InspectWalletAdoption(source, target, kSmallChain).reason, std::string(reason));
        const auto report = AdoptWallets(source, target, kSmallChain);
        CHECK_EQ(report.reason, std::string(reason));
        CHECK_EQ(fs::exists(target), target_existed);
        if (target_existed) CHECK(Snapshot(target) == before);
        if (fs::exists(source)) CHECK(Snapshot(source) == source_before);
        CHECK(Printed(report, true).find(std::string("result=refused\nreason=") + reason + "\n") != std::string::npos);
    };
    Folder parent("dst");
    const auto target = parent.path / "Dinero-full";
    { Folder s("src"); refused(s.path / "absent", target, "source_missing"); }
    { Folder s("src"); MakeSource(s.path); refused(s.path, s.path, "source_is_target"); }
    // The new folder must not lie inside the old one (its chain, its lock file
    // and the copies would all be written into the old folder), however the
    // path is spelled, nor around it.
    { Folder s("src"); MakeSource(s.path);
      refused(s.path, s.path / "recovery", "target_inside_source");
      refused(s.path, s.path / "wallets", "target_inside_source");
      refused(s.path, s.path / "hd_wallet", "target_inside_source");
      refused(s.path, s.path / "wallets" / "deep" / "er", "target_inside_source");
      refused(s.path, s.path / "blockchain" / ".." / "wallets" / "x", "target_inside_source");
      CHECK_EQ(AdoptionPathConflict(s.path, s.path / "wallets"), std::string("target_inside_source"));
      // Through a link that leads into the old folder part way along the path.
      { Folder links("links"); std::error_code link_error;
        fs::create_directories(s.path / "extra");
        fs::create_directory_symlink(s.path / "extra", links.path / "sub", link_error);
        if (!link_error) {
            refused(s.path, links.path / "sub" / "new", "target_inside_source");
            CHECK(!fs::exists(s.path / "extra" / "new"));
            refused(s.path, links.path / "sub" / "deeper" / "new", "target_inside_source");
        }
        fs::remove_all(s.path / "extra"); }
      CHECK_EQ(AdoptionPathConflict(s.path, s.path), std::string("source_is_target"));
      CHECK_EQ(AdoptionPathConflict(s.path, target), std::string()); }
    { Folder around("around"); MakeSource(around.path / "old");
      refused(around.path / "old", around.path, "source_inside_target");
      CHECK_EQ(AdoptionPathConflict(around.path / "old", around.path), std::string("source_inside_target")); }
    // Old wallet stores or a key file at the top of the old folder.
    for (const char* name : {"wallet.dat", "wallet.db", "mediator_key.dat"}) {
        Folder s("src"); MakeSource(s.path); std::ofstream(s.path / name) << "old material";
        refused(s.path, target, "source_unregistered_wallet_file");
        CHECK(Printed(InspectWalletAdoption(s.path, target, kSmallChain), false).find(std::string("\ndetail=") + name + "\n") != std::string::npos);
    }
    // A seed kept in the old sidecar file is not understood here.
    { Folder s("src"); MakeSource(s.path); std::ofstream(s.path / "wallet.conf") << "seed_hex=00";
      refused(s.path, target, "source_has_legacy_seed_file"); }
    { Folder s("src"); fs::create_directories(s.path / "wallets"); refused(s.path, target, "source_registry_missing"); }
    { Folder s("src"); MakeSource(s.path); Sql(s.path / "wallet_registry.db", "DELETE FROM wallets;");
      fs::remove(s.path / "wallets" / "wallet_Savings.db"); fs::remove(s.path / "wallets" / "v7_p2mr_Savings.sqlite");
      fs::remove(s.path / "wallets" / "shielded_notes_Savings.sqlite");
      for (const char* x : {"wallet_mining wallet.db", "wallet_mining wallet.db-wal", "wallet_mining wallet.db-shm"})
          fs::remove(s.path / "wallets" / x);
      refused(s.path, target, "source_no_wallets"); }
    { Folder s("src"); MakeSource(s.path); Sql(s.path / "wallet_registry.db", "DROP TABLE wallets;");
      refused(s.path, target, "source_registry_unknown"); }
    { Folder s("src"); MakeSource(s.path); std::ofstream(s.path / "wallet_registry.db", std::ios::trunc) << "not a database";
      fs::remove(s.path / "wallet_registry.db-wal"); fs::remove(s.path / "wallet_registry.db-shm");
      refused(s.path, target, "source_registry_unreadable"); }
    { Folder s("src"); MakeSource(s.path); fs::remove(s.path / "wallets" / "wallet_Savings.db");
      refused(s.path, target, "source_wallet_file_missing"); }
    { Folder s("src"); MakeSource(s.path); std::ofstream(s.path / "wallets" / "wallet_Forgotten.db") << "keys?";
      refused(s.path, target, "source_unregistered_wallet_file"); }
    { Folder s("src"); MakeSource(s.path);
      Sql(s.path / "wallet_registry.db", "UPDATE wallets SET name='../escape' WHERE id=3;");
      refused(s.path, target, "source_wallet_name_unsafe"); }
    // Every kind of name that could step outside wallets/ or break a path.
    for (const char* name : {"a/b", "a\\b", "C:evil", ".", "..", "tab\there", "bell\x07"}) {
        Folder s("src"); MakeSource(s.path);
        Sql(s.path / "wallet_registry.db", std::string("UPDATE wallets SET name='") + name + "' WHERE id=3;");
        refused(s.path, target, "source_wallet_name_unsafe");
    }
    { Folder s("src"); MakeSource(s.path);
      Sql(s.path / "wallet_registry.db", "UPDATE wallets SET name='" + std::string(129, 'n') + "' WHERE id=3;");
      refused(s.path, target, "source_wallet_name_unsafe"); }
    // A wallet file that opens as a database but is damaged inside is caught
    // by the check on the copy, and the new folder is left as it was.
    { Folder s("src"); MakeSource(s.path);
      const auto wallet = s.path / "wallets" / "wallet_Savings.db";
      Sql(wallet, "CREATE TABLE filler(x BLOB);INSERT INTO filler VALUES(zeroblob(40000));");
      { std::fstream damage(wallet, std::ios::in | std::ios::out | std::ios::binary);
        damage.seekp(4096);   // the first table's root page
        const std::string junk(200, '\x5a'); damage.write(junk.data(), std::streamsize(junk.size())); }
      const auto broken = AdoptWallets(s.path, target, kSmallChain);
      CHECK_EQ(broken.reason, std::string("verify_failed"));
      CHECK_EQ(RecoveryTargetState(target), std::string());
      std::error_code gone; fs::remove_all(target, gone); }
    { Folder s("src"), t("dst2"); MakeSource(s.path); fs::create_directories(t.path / "wallets");
      std::ofstream(t.path / "wallets" / "wallet_Mine.db") << "someone's wallet";
      refused(s.path, t.path, "target_has_wallets"); }
    { Folder s("src"), t("dst2"); MakeSource(s.path); std::ofstream(t.path / "wallet_registry.db") << "x";
      refused(s.path, t.path, "target_has_wallets"); }
    // A destination that only has its own seed store is still somebody's wallet material.
    { Folder s("src"), t("dst2"); MakeSource(s.path); fs::create_directories(t.path / "hd_wallet");
      std::ofstream(t.path / "hd_wallet" / "wallet_state.db") << "another seed";
      refused(s.path, t.path, "target_has_wallets"); }
    // Which wallets have private accounts is read from the wallet file.
    { Folder s("src"); MakeSource(s.path);
      const auto private_accounts = [&] {
          std::string out;
          for (const auto& wallet : InspectWalletAdoption(s.path, target, kSmallChain).wallets)
              out += wallet.name + (wallet.has_private_accounts ? "=1 " : "=0 ");
          return out; };
      CHECK_EQ(private_accounts(), std::string("Savings=0 mining wallet=0 "));
      Sql(s.path / "wallets" / "wallet_Savings.db", "CREATE TABLE orchard_wallet_snapshots(account INTEGER);");
      CHECK_EQ(private_accounts(), std::string("Savings=0 mining wallet=0 "));
      Sql(s.path / "wallets" / "wallet_Savings.db", "INSERT INTO orchard_wallet_snapshots VALUES(0);");
      const auto before = Snapshot(s.path);
      CHECK_EQ(private_accounts(), std::string("Savings=1 mining wallet=0 "));
      CHECK(Snapshot(s.path) == before); }
    // Swap files hold secrets that cannot be re-derived: such a folder is not moved.
    { Folder s("src"); MakeSource(s.path); fs::create_directories(s.path / "swaps");
      std::ofstream(s.path / "swaps" / "offer-1.json") << "{}";
      refused(s.path, target, "source_has_swaps"); }
    // A pool operator's ledger (payouts owed) is not moved and not dropped.
    { Folder s("src"); MakeSource(s.path); fs::create_directories(s.path / "pool");
      std::ofstream(s.path / "pool" / "pool_accounting.sqlite") << "ledger";
      refused(s.path, target, "source_has_pool_ledger"); }
    // An empty swaps folder is nothing to lose.
    { Folder s("src"); MakeSource(s.path); fs::create_directories(s.path / "swaps");
      CHECK_EQ(InspectWalletAdoption(s.path, target, kSmallChain).reason, std::string()); }
    // A swaps folder holding only the public Bitcoin header cache is fine;
    // the cache beside anything else is still a swap folder.
    { Folder s("src"); MakeSource(s.path); fs::create_directories(s.path / "swaps");
      std::ofstream(s.path / "swaps" / "btc_headers.bin") << "headers";
      CHECK_EQ(InspectWalletAdoption(s.path, target, kSmallChain).reason, std::string());
      std::ofstream(s.path / "swaps" / "offer-1.json") << "{}";
      refused(s.path, target, "source_has_swaps"); }
    // A path with a line break could write a second state line into the marker.
    { Folder s("src"); MakeSource(s.path);
      CHECK_EQ(InspectWalletAdoption(s.path, parent.path / "new\nstate=complete", kSmallChain).reason,
               std::string("target_not_writable"));
      CHECK_EQ(InspectWalletAdoption(s.path / "x\ny", target, kSmallChain).reason, std::string("source_missing")); }
#ifndef _WIN32
    // A link inside the seed folder's subfolders is refused, not followed.
    { Folder s("src"); MakeSource(s.path); fs::create_directories(s.path / "hd_wallet" / "backups");
      fs::create_symlink(s.path / "wallet_registry.db", s.path / "hd_wallet" / "backups" / "link");
      refused(s.path, target, "source_linked_path"); }
#endif
#ifndef _WIN32
    { Folder s("src"); MakeSource(s.path);
      const auto real = s.path / "elsewhere.db"; fs::rename(s.path / "wallets" / "wallet_Savings.db", real);
      fs::create_symlink(real, s.path / "wallets" / "wallet_Savings.db");
      // The moved file is outside wallets/, so only the link is seen there.
      CHECK_EQ(InspectWalletAdoption(s.path, target, kSmallChain).reason, std::string("source_linked_path"));
      CHECK_EQ(AdoptWallets(s.path, target, kSmallChain).reason, std::string("source_linked_path"));
      CHECK(!fs::exists(target)); }
    // Each other place a link could stand in for wallet material.
    { Folder s("src"), away("away"); MakeSource(s.path);   // the registry
      fs::rename(s.path / "wallet_registry.db", away.path / "registry.db");
      fs::create_symlink(away.path / "registry.db", s.path / "wallet_registry.db");
      refused(s.path, target, "source_linked_path"); }
    { Folder s("src"), away("away"); MakeSource(s.path);   // the wallets folder
      fs::rename(s.path / "wallets", away.path / "wallets");
      fs::create_directory_symlink(away.path / "wallets", s.path / "wallets");
      refused(s.path, target, "source_linked_path"); }
    { Folder s("src"), away("away"); MakeSource(s.path);   // the seed folder
      fs::rename(s.path / "hd_wallet", away.path / "hd_wallet");
      fs::create_directory_symlink(away.path / "hd_wallet", s.path / "hd_wallet");
      refused(s.path, target, "source_linked_path"); }
    { Folder s("src"), away("away"); MakeSource(s.path);   // a file in the seed folder
      fs::rename(s.path / "hd_wallet" / "wallet_state.db", away.path / "state.db");
      fs::create_symlink(away.path / "state.db", s.path / "hd_wallet" / "wallet_state.db");
      refused(s.path, target, "source_linked_path"); }
    { Folder s("src"), away("away"); MakeSource(s.path);   // an imported descriptor wallet
      fs::rename(s.path / "wallets" / "descriptor_Imported.db", away.path / "d.db");
      fs::create_symlink(away.path / "d.db", s.path / "wallets" / "descriptor_Imported.db");
      refused(s.path, target, "source_linked_path"); }
    { Folder s("src"), away("away"); MakeSource(s.path);   // a side store
      fs::rename(s.path / "wallets" / "v7_p2mr_Savings.sqlite", away.path / "p.sqlite");
      fs::create_symlink(away.path / "p.sqlite", s.path / "wallets" / "v7_p2mr_Savings.sqlite");
      refused(s.path, target, "source_linked_path"); }
    { Folder s("src"), links("links"); MakeSource(s.path); // the old folder itself
      fs::create_directory_symlink(s.path, links.path / "old");
      CHECK_EQ(InspectWalletAdoption(links.path / "old", target, kSmallChain).reason, std::string("source_linked_path")); }
    { Folder s("src"), links("links"), real("real"); MakeSource(s.path);   // the new folder itself
      fs::create_directory_symlink(real.path, links.path / "new");
      CHECK_EQ(InspectWalletAdoption(s.path, links.path / "new", kSmallChain).reason, std::string("target_linked_path"));
      CHECK_EQ(AdoptWallets(s.path, links.path / "new", kSmallChain).reason, std::string("target_linked_path"));
      CHECK(Snapshot(real.path).empty()); }
#endif
    // Not enough room for the chain: refused, and the two numbers are reported.
    { Folder s("src"); MakeSource(s.path);
      const uint64_t impossible = ~0ull >> 2;
      const auto report = AdoptWallets(s.path, target, impossible);
      CHECK_EQ(report.reason, std::string("target_insufficient_space"));
      CHECK(report.required_free_bytes > impossible); CHECK(report.target_free_bytes > 0);
      CHECK(report.target_free_bytes < report.required_free_bytes);
      CHECK(!fs::exists(target));
      // With the chain already present only the wallet copies need room.
      // An empty chain folder is not a chain: the room is still required.
      Folder hollow("hollow"); fs::create_directories(hollow.path / "blockchain" / "chaindb");
      const auto still = InspectWalletAdoption(s.path, hollow.path, impossible);
      CHECK_EQ(still.reason, std::string("target_insufficient_space")); CHECK(!still.target_has_chain);
      Folder synced("synced"); fs::create_directories(synced.path / "blockchain" / "chaindb");
      std::ofstream(synced.path / "blockchain" / "chaindb" / "CURRENT") << "MANIFEST-000001\n";
      const auto ready = InspectWalletAdoption(s.path, synced.path, impossible);
      CHECK_EQ(ready.reason, std::string()); CHECK(ready.target_has_chain);
      CHECK(ready.required_free_bytes < (1ull << 30)); }
}
} // namespace

size_t ScratchFolders() {
    size_t n = 0;
    for (const auto& entry : fs::directory_iterator(fs::temp_directory_path()))
        if (Utf8(entry.path().filename()).rfind("dinero-adopt-", 0) == 0) ++n;
    return n;
}

// The same old folder reached through another spelling is still the same
// source: a rerun completes or confirms the copy instead of refusing it.
void TheSameSourceUnderAnotherSpellingIsRecognised() {
    Folder old_data("src"), parent("dst"), links("links");
    MakeSource(old_data.path);
    const auto target = parent.path / "Dinero-full";
    CHECK_EQ(AdoptWallets(old_data.path, target, kSmallChain).reason, std::string());
    std::error_code error;
    const auto alias = links.path / "alias";
    fs::create_directory_symlink(old_data.path.parent_path(), alias, error);
    if (!error) {   // not every Windows account may create links
        const auto again = AdoptWallets(alias / old_data.path.filename(), target, kSmallChain);
        CHECK_EQ(again.reason, std::string()); CHECK(again.already_adopted);
    }
    Folder other("other"); MakeSource(other.path, false);
    CHECK_EQ(AdoptWallets(other.path, target, kSmallChain).reason, std::string("target_other_source"));
}

// A wallet named with non-English letters left a second registry row under
// the name as typed, with no file. The folder is still recovered: the real
// wallet travels, the empty row is kept as it was and reported.
void ARegistryRowThatNeverHadAFileDoesNotBlockTheCopy() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    const std::string typed = "\xC5\xA0tednja";   // "Stednja" with a caron
    // The wallet itself, as the older node stored it: row and file "tednja".
    Sql(old_data.path / "wallets" / "wallet_tednja.db", "CREATE TABLE keys(k TEXT);INSERT INTO keys VALUES('s');");
    Sql(old_data.path / "wallet_registry.db", "INSERT INTO wallets(id,name,path) VALUES(10,'tednja','" +
        Utf8(old_data.path / "wallets" / "wallet_tednja.db") + "');");
    const auto orphan_file = (old_data.path / "wallets" / Utf8Path("wallet_" + typed + ".db")); const auto orphan = Utf8(orphan_file);
    Sql(old_data.path / "wallet_registry.db",
        "INSERT INTO wallets(id,name,path) VALUES(11,'" + typed + "','" + orphan + "');PRAGMA wal_checkpoint(TRUNCATE);");
    const auto target = parent.path / "Dinero-full";
    const auto seen = InspectWalletAdoption(old_data.path, target, kSmallChain);
    CHECK_EQ(seen.reason, std::string()); CHECK_EQ(seen.empty_rows, size_t(1)); CHECK_EQ(seen.wallets.size(), size_t(3));
    CHECK(Printed(seen, false).find("\nempty_rows=1\n") != std::string::npos);
    const auto report = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK_EQ(report.reason, std::string()); CHECK_EQ(report.empty_rows, size_t(1));
    CHECK(fs::exists(target / "wallets" / "wallet_Savings.db"));
    CHECK(!fs::exists(target / "wallets" / Utf8Path("wallet_" + typed + ".db")));
    // The empty row came along and now points inside the new folder too.
    CHECK_EQ(Query(target / "wallet_registry.db", "SELECT COUNT(*) FROM wallets"), std::string("4|\n"));
    CHECK(fs::exists(target / "wallets" / "wallet_tednja.db"));
    CHECK(Query(target / "wallet_registry.db", "SELECT path FROM wallets WHERE id=11").find("Dinero-full") != std::string::npos);
    // A row under an ordinary name with no file is still a missing wallet.
    Folder lost("lost"); MakeSource(lost.path);
    fs::remove(lost.path / "wallets" / "wallet_Savings.db");
    CHECK_EQ(InspectWalletAdoption(lost.path, parent.path / "other", kSmallChain).reason, std::string("source_wallet_file_missing"));
    // A typed-name row with no wallet under the older cleaned name is a
    // missing wallet too (a newer node stores such a wallet under this very name).
    Folder alone("alone"); MakeSource(alone.path);
    Sql(alone.path / "wallet_registry.db", "INSERT INTO wallets(id,name,path) VALUES(11,'" + typed + "','x');PRAGMA wal_checkpoint(TRUNCATE);");
    CHECK_EQ(InspectWalletAdoption(alone.path, parent.path / "other3", kSmallChain).reason, std::string("source_wallet_file_missing"));
    // So is one whose cleaned-name row exists but has lost its file.
    Folder gone("gone"); MakeSource(gone.path);
    Sql(gone.path / "wallet_registry.db", "INSERT INTO wallets(id,name,path) VALUES(10,'tednja','y');"
        "INSERT INTO wallets(id,name,path) VALUES(11,'" + typed + "','x');PRAGMA wal_checkpoint(TRUNCATE);");
    CHECK_EQ(InspectWalletAdoption(gone.path, parent.path / "other4", kSmallChain).reason, std::string("source_wallet_file_missing"));
    // And a typed-name row with anything stored under it is not passed over.
    Folder odd("odd"); MakeSource(odd.path);
    Sql(odd.path / "wallets" / "wallet_tednja.db", "CREATE TABLE keys(k TEXT);");
    Sql(odd.path / "wallet_registry.db", "INSERT INTO wallets(id,name,path) VALUES(10,'tednja','y');"
        "INSERT INTO wallets(id,name,path) VALUES(11,'" + typed + "','x');PRAGMA wal_checkpoint(TRUNCATE);");
    Sql(odd.path / "wallets" / Utf8Path("v7_p2mr_" + typed + ".sqlite"), "CREATE TABLE p2mr(a TEXT);");
    CHECK_EQ(InspectWalletAdoption(odd.path, parent.path / "other2", kSmallChain).reason, std::string("source_wallet_file_missing"));
}

// Deleting a wallet leaves its side stores in wallets/. They must not stop a
// recovery, must not be copied, and must be reported.
void SideStoresOfADeletedWalletAreLeftBehindNotCopied() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    Sql(old_data.path / "wallets" / "v7_p2mr_Gone.sqlite", "CREATE TABLE p2mr(a TEXT);INSERT INTO p2mr VALUES('old-key');");
    Sql(old_data.path / "wallets" / "shielded_notes_Gone.sqlite", "PRAGMA journal_mode=WAL;CREATE TABLE notes(n TEXT);");
    fs::create_directories(old_data.path / "wallets" / "leftover" / "Gone-1700000000");
    std::ofstream(old_data.path / "wallets" / "leftover" / "Gone-1700000000" / "v7_p2mr_Gone.sqlite") << "moved aside";
    const auto before = Snapshot(old_data.path);
    const auto target = parent.path / "Dinero-full";
    const auto seen = InspectWalletAdoption(old_data.path, target, kSmallChain);
    CHECK_EQ(seen.reason, std::string()); CHECK(seen.left_behind >= 3); CHECK_EQ(seen.wallets.size(), size_t(2));
    CHECK(Printed(seen, false).find("\nleft_behind=" + std::to_string(seen.left_behind) + "\n") != std::string::npos);
    const auto report = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK_EQ(report.reason, std::string());
    CHECK(!fs::exists(target / "wallets" / "v7_p2mr_Gone.sqlite"));
    CHECK(!fs::exists(target / "wallets" / "shielded_notes_Gone.sqlite"));
    CHECK(!fs::exists(target / "wallets" / "leftover"));
    CHECK(fs::exists(target / "wallets" / "v7_p2mr_Savings.sqlite"));
    CHECK(Snapshot(old_data.path) == before);
    // A wallet database with no registry row is still refused, and so are its stores.
    Folder stray("stray"); MakeSource(stray.path);
    Sql(stray.path / "wallets" / "wallet_Stray.db", "CREATE TABLE keys(k TEXT);");
    Sql(stray.path / "wallets" / "v7_p2mr_Stray.sqlite", "CREATE TABLE p2mr(a TEXT);");
    CHECK_EQ(InspectWalletAdoption(stray.path, parent.path / "o1", kSmallChain).reason, std::string("source_unregistered_wallet_file"));
    // Any other folder or file in wallets/ is still refused.
    Folder other("other"); MakeSource(other.path);
    fs::create_directories(other.path / "wallets" / "backup");
    CHECK_EQ(InspectWalletAdoption(other.path, parent.path / "o2", kSmallChain).reason, std::string("source_unregistered_wallet_file"));
}

// A node that removed records the chain does not contain keeps, beside the
// wallet, a full copy from before and a list of what it removed. They must not
// stop a later recovery from that folder, must not be copied, and are reported.
void SetAsideFilesBesideAWalletAreLeftBehindNotCopied() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    const std::string tip = "0123456789abcdef";
    const std::vector<std::string> passed = {
        "wallet_Savings.db.backup-before-set-aside-" + tip + ".sqlite",
        "wallet_Savings.db.recovery-set-aside-" + tip + ".jsonl",
        "wallet_Savings.db.recovery-set-aside-" + tip + "-2.jsonl",
        "wallet_Savings.db.recovery-set-aside-" + tip + "-2.jsonl.tmp",
        "wallet_Savings.db.backup-before-set-aside-" + tip + ".sqlite.tmp",
        // Its wallet was deleted since: still nothing to copy.
        "wallet_Gone.db.backup-before-set-aside-" + tip + ".sqlite"};
    for (const auto& name : passed) std::ofstream(old_data.path / "wallets" / name) << "kept by the node";
    const auto before = Snapshot(old_data.path);
    const auto target = parent.path / "Dinero-full";
    const auto seen = InspectWalletAdoption(old_data.path, target, kSmallChain);
    CHECK_EQ(seen.reason, std::string()); CHECK_EQ(seen.left_behind, passed.size());
    CHECK_EQ(seen.wallets.size(), size_t(2));
    const auto report = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK_EQ(report.reason, std::string());
    for (const auto& name : passed) CHECK(!fs::exists(target / "wallets" / name));
    CHECK(fs::exists(target / "wallets" / "wallet_Savings.db"));
    CHECK(Snapshot(old_data.path) == before);
    // Only those exact names: anything close to them is still refused.
    int n = 0;
    for (const std::string& name : std::vector<std::string>{
            "wallet_Savings.db.backup-before-set-aside-" + tip + ".db",
            "wallet_Savings.db.backup-before-set-aside-0123456789abcde.sqlite",
            "wallet_Savings.db.backup-before-set-aside-0123456789ABCDEF.sqlite",
            "wallet_Savings.db.recovery-set-aside-" + tip + "-.jsonl",
            "wallet_Savings.db.recovery-set-aside-" + tip + "-x.jsonl",
            "wallet_Savings.db.recovery-set-aside-" + tip + ".jsonl.tmp.tmp",
            "Savings.backup-before-set-aside-" + tip + ".sqlite",
            "wallet_.db.backup-before-set-aside-" + tip + ".sqlite",
            "wallet_Savings.db.backup-before-set-aside-" + tip + ".sqlite-wal"}) {
        Folder near("near" + std::to_string(n)); MakeSource(near.path);
        std::ofstream(near.path / "wallets" / name) << "x";
        CHECK_EQ(InspectWalletAdoption(near.path, parent.path / ("n" + std::to_string(n)), kSmallChain).reason,
                 std::string("source_unregistered_wallet_file"));
        ++n;
    }
    // A folder under one of the names is not a file the node wrote.
    Folder dir("dir"); MakeSource(dir.path);
    fs::create_directories(dir.path / "wallets" / passed[0]);
    CHECK_EQ(InspectWalletAdoption(dir.path, parent.path / "d1", kSmallChain).reason, std::string("source_unregistered_wallet_file"));
#ifndef _WIN32
    Folder linked("linked"); MakeSource(linked.path);
    fs::create_symlink(linked.path / "wallets" / "wallet_Savings.db", linked.path / "wallets" / passed[0]);
    CHECK_EQ(InspectWalletAdoption(linked.path, parent.path / "l1", kSmallChain).reason, std::string("source_linked_path"));
#endif
}

// The seed folder travels whole, subfolders included: the node keeps backups
// of an imported seed file in hd_wallet/backups/.
void TheSeedFolderIsCopiedWithItsSubfolders() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    fs::create_directories(old_data.path / "hd_wallet" / "backups" / "older");
    std::ofstream(old_data.path / "hd_wallet" / "backups" / "wallet.conf.1700000000.bak", std::ios::binary) << "seed-backup-1";
    std::ofstream(old_data.path / "hd_wallet" / "backups" / "older" / "wallet.conf.1600000000.bak", std::ios::binary) << "seed-backup-0";
    const auto before = Snapshot(old_data.path);
    const auto target = parent.path / "Dinero-full";
    CHECK_EQ(AdoptWallets(old_data.path, target, kSmallChain).reason, std::string());
    const auto bytes = [](const fs::path& file) { std::ifstream in(file, std::ios::binary); std::ostringstream o; o << in.rdbuf(); return o.str(); };
    CHECK_EQ(bytes(target / "hd_wallet" / "wallet_state.db"), std::string("encrypted-folder-seed"));
    CHECK_EQ(bytes(target / "hd_wallet" / "backups" / "wallet.conf.1700000000.bak"), std::string("seed-backup-1"));
    CHECK_EQ(bytes(target / "hd_wallet" / "backups" / "older" / "wallet.conf.1600000000.bak"), std::string("seed-backup-0"));
    CHECK(Snapshot(old_data.path) == before);
}

// "Already copied" is only true for the wallets that were copied. The same
// place holding a different wallet list (another disk at the same mount
// point, a restored backup, a wallet created since) must not pass for done.
void ADifferentWalletListAtTheSamePlaceIsNotAlreadyCopied() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path);
    const auto target = parent.path / "Dinero-full";
    CHECK_EQ(AdoptWallets(old_data.path, target, kSmallChain).reason, std::string());
    CHECK(InspectWalletAdoption(old_data.path, target, kSmallChain).already_adopted);
    const auto copied = Snapshot(target);
    // A wallet appears in the old folder afterwards.
    Sql(old_data.path / "wallets" / "wallet_Later.db", "CREATE TABLE keys(k TEXT);INSERT INTO keys VALUES('later-seed');");
    Sql(old_data.path / "wallet_registry.db", "INSERT INTO wallets(id,name,path) VALUES(12,'Later','" +
        Utf8(old_data.path / "wallets" / "wallet_Later.db") + "');PRAGMA wal_checkpoint(TRUNCATE);");
    const auto seen = InspectWalletAdoption(old_data.path, target, kSmallChain);
    CHECK_EQ(seen.reason, std::string("source_changed")); CHECK(!seen.already_adopted);
    const auto again = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK_EQ(again.reason, std::string("source_changed"));
    CHECK(Printed(again, true).find("result=refused\nreason=source_changed\n") != std::string::npos);
    CHECK(Snapshot(target) == copied);
    // A marker written before the list existed is accepted as before.
    Folder legacy_old("src"), legacy_parent("dst");
    MakeSource(legacy_old.path);
    const auto legacy = legacy_parent.path / "Dinero-full";
    CHECK_EQ(AdoptWallets(legacy_old.path, legacy, kSmallChain).reason, std::string());
    std::ofstream(legacy / kRecoveryTargetMarker, std::ios::trunc)
        << "wallet_recovery_target_version=1\nstate=complete\nsource="
        << Utf8(fs::absolute(legacy_old.path).lexically_normal()) << "\n";
    CHECK(InspectWalletAdoption(legacy_old.path, legacy, kSmallChain).already_adopted);
}

// A wallet whose "encrypted" setting is still only in its write-ahead log
// (the node was killed, or is being copied from a backup taken while it ran):
// the copy must report it locked. Reading the old file in place cannot see
// the log; the settled copy can.
void LockedIsReadFromTheSettledCopy() {
    Folder old_data("src"), parent("dst");
    MakeSource(old_data.path, false);
    const auto wallet = old_data.path / "wallets" / "wallet_Late.db";
    Sql(wallet, "PRAGMA journal_mode=WAL;CREATE TABLE keys(k TEXT);INSERT INTO keys VALUES('late-seed');PRAGMA wal_checkpoint(TRUNCATE);");
    Sql(old_data.path / "wallet_registry.db", "INSERT INTO wallets(id,name,path,encrypted) VALUES(8,'Late','" +
        Utf8(wallet) + "',0);PRAGMA wal_checkpoint(TRUNCATE);");
    // A connection that stays open keeps its commit in the log, uncheckpointed.
    sqlite3* open_wallet = nullptr;
    CHECK(sqlite3_open(Utf8(wallet).c_str(), &open_wallet) == SQLITE_OK);
    CHECK(sqlite3_exec(open_wallet, "PRAGMA wal_autocheckpoint=0;"
        "CREATE TABLE encryption_metadata(id INTEGER PRIMARY KEY,encrypted INTEGER);"
        "INSERT INTO encryption_metadata VALUES(1,1);", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(fs::file_size(Utf8Path(Utf8(wallet) + "-wal")) > 0);
    const auto target = parent.path / "Dinero-full";
    const auto report = AdoptWallets(old_data.path, target, kSmallChain);
    CHECK(sqlite3_close(open_wallet) == SQLITE_OK);
    CHECK_EQ(report.reason, std::string());
    bool found = false;
    for (const auto& w : report.wallets) if (w.name == "Late") { found = true; CHECK(w.encrypted); }
    CHECK(found);
    CHECK(Printed(report, true).find("wallet=8 locked=1 ") != std::string::npos);
    CHECK_EQ(Query(target / "wallets" / "wallet_Late.db", "SELECT encrypted FROM encryption_metadata WHERE id=1"), std::string("1|\n"));
}

#ifndef _WIN32
// A marker that cannot even be examined is not "no marker".
void AMarkerThatCannotBeExaminedIsUnfinished() {
    if (::geteuid() == 0) return;   // permissions do not bind root
    Folder folder("locked-dir");
    const auto inner = folder.path / "data";
    fs::create_directories(inner);
    std::ofstream(inner / kRecoveryTargetMarker) << "wallet_recovery_target_version=1\nstate=complete\nsource=/x\n";
    fs::permissions(inner, fs::perms::none);
    const auto state = RecoveryTargetState(inner);
    fs::permissions(inner, fs::perms::owner_all);
    CHECK_EQ(state, std::string("unfinished"));
}
#endif

// Folder names outside ASCII (a Windows profile with an accented name).
void FoldersWithNonAsciiNamesWork() {
    Folder parent("dst");
    const auto old_data = parent.path / fs::path(std::u8string(u8"Jos\u00e9 old"));
    const auto target = parent.path / fs::path(std::u8string(u8"Jos\u00e9 new"));
    MakeSource(old_data);
    const auto report = AdoptWallets(old_data, target, kSmallChain);
    CHECK_EQ(report.reason, std::string()); CHECK_EQ(report.wallets.size(), size_t(2));
    CHECK(report.wallets[1].encrypted);   // read from the wallet file in place
    CHECK_EQ(RecoveryTargetState(target), std::string("complete"));
    CHECK(fs::exists(target / "wallets" / "wallet_Savings.db"));
}

int main() {
    const auto scratch_before = ScratchFolders();
    // The room asked of an empty new folder is a few times the measured size
    // of a freshly synced chain (8.3 GiB in December 2026): enough headroom,
    // and not so much that an ordinary laptop is turned away.
    CHECK(kFullHistoryBytes >= (16ull << 30)); CHECK(kFullHistoryBytes <= (64ull << 30));
    { Folder s("src"), d("dst"); MakeSource(s.path);
      const auto plain = InspectWalletAdoption(s.path, d.path / "new");
      CHECK(plain.required_free_bytes >= kFullHistoryBytes);
      CHECK(plain.required_free_bytes < kFullHistoryBytes + (1ull << 30)); }
    TheSameSourceUnderAnotherSpellingIsRecognised();
    FoldersWithNonAsciiNamesWork();
    ARegistryRowThatNeverHadAFileDoesNotBlockTheCopy();
    TheSeedFolderIsCopiedWithItsSubfolders();
    ADifferentWalletListAtTheSamePlaceIsNotAlreadyCopied();
    LockedIsReadFromTheSettledCopy();
#ifndef _WIN32
    AMarkerThatCannotBeExaminedIsUnfinished();
#endif
    SideStoresOfADeletedWalletAreLeftBehindNotCopied();
    SetAsideFilesBesideAWalletAreLeftBehindNotCopied();
    InspectChangesNothingAndListsWallets();
    AdoptCopiesRewritesPathsAndLeavesTheOldFolderAlone();
    RebuildCoverageOnlyInTheNewWalletCopy();
    RefuseAmbiguousOrIndirectCoverageChanges();
    AnInterruptedCopyIsRedoneAndNeverLooksFinished();
    AFailedCopyLeavesTheNewFolderAsItWas();
    RefusalsHappenBeforeAnythingIsWritten();
    // Private copies of the registry and wallets were made to read them; none may remain.
    CHECK_EQ(ScratchFolders(), scratch_before);
    std::printf("wallet adoption: all %d checks passed\n", g_checks);
    return 0;
}
