#include "daemon/wallet_adoption.h"
#include "wallet/wallet_paths.h"
#include "wallet/wallet_store_files.h"

#include <sqlite3.h>

#include <algorithm>
#include <fstream>
#include <memory>
#include <cstdio>
#include <ostream>
#include <random>
#include <set>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace dinero::daemon {
namespace {
namespace fs = std::filesystem;

// Text for a path, and back, always UTF-8. path::string() is the ANSI code
// page on Windows: it names another file for any non-English letter, and it
// throws for a letter the code page does not have. Wallet names, SQLite file
// names, the registry's stored paths and the marker are all UTF-8, as in the
// node (wallet/wallet_paths.h).
std::string Utf8(const fs::path& path) { return wallet::Utf8String(path); }

struct Refusal {
    std::string reason, detail;
};
[[noreturn]] void Refuse(std::string reason, std::string detail = {}) {
    throw Refusal{std::move(reason), std::move(detail)};
}

const char* const kSidecars[] = {"", "-wal", "-shm", "-journal"};
const char* const kStaging = ".wallet-adoption-staging";

bool Exists(const fs::path& path) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    return !error && status.type() != fs::file_type::not_found;
}
bool IsLink(const fs::path& path) {
    std::error_code error;
    return fs::is_symlink(fs::symlink_status(path, error)) && !error;
}
// Wallet names become file names. Accept only what the wallet itself writes.
bool SafeName(const std::string& name) {
    if (name.empty() || name.size() > 128 || name == "." || name == "..") return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return c >= 0x20 && c != '/' && c != '\\' && c != ':' && c != 0x7f;
    });
}
uint64_t FileBytes(const fs::path& path) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    return error ? 0 : uint64_t(size);
}
uint64_t FamilyBytes(const fs::path& db) {
    uint64_t total = 0;
    for (const auto* suffix : kSidecars) {
        auto file = db; file += suffix;
        if (Exists(file)) total += FileBytes(file);
    }
    return total;
}
fs::path NearestExisting(fs::path path) {
    path = fs::absolute(path).lexically_normal();
    while (!path.empty() && !Exists(path)) {
        const auto parent = path.parent_path();
        if (parent == path) break;
        path = parent;
    }
    return path;
}
uint64_t FreeBytes(const fs::path& path) {
    std::error_code error;
    const auto space = fs::space(NearestExisting(path), error);
    return error ? 0 : uint64_t(space.available);
}

struct Db {
    sqlite3* raw = nullptr;
    ~Db() { if (raw) sqlite3_close(raw); }
};
struct Statement {
    sqlite3_stmt* raw = nullptr;
    ~Statement() { if (raw) sqlite3_finalize(raw); }
};

// A new folder only this user can enter, with a name nobody can predict.
fs::path PrivateScratch() {
    std::error_code error;
    const auto base = fs::temp_directory_path(error);
    if (error) Refuse("source_registry_unreadable");
    std::random_device entropy;
    for (int attempt = 0; attempt < 16; ++attempt) {
        std::string name = "dinero-adopt-";
        for (int i = 0; i < 4; ++i) {
            char part[9]; std::snprintf(part, sizeof part, "%08x", unsigned(entropy()));
            name += part;
        }
        const auto dir = base / name;
        if (!fs::create_directory(dir, error) || error) { error.clear(); continue; }  // exists: never reuse
        fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, error);
        if (error) { fs::remove_all(dir, error); Refuse("source_registry_unreadable"); }
        return dir;
    }
    Refuse("source_registry_unreadable");
}

// Same question the wallet itself asks when it is opened.
bool WalletFileEncrypted(sqlite3* db) {
    sqlite3_stmt* raw = nullptr;
    bool encrypted = false;
    if (sqlite3_prepare_v2(db, "SELECT encrypted FROM encryption_metadata WHERE id = 1 LIMIT 1", -1, &raw, nullptr) == SQLITE_OK) {
        if (sqlite3_step(raw) == SQLITE_ROW) encrypted = sqlite3_column_int(raw, 0) == 1;
    }
    if (raw) sqlite3_finalize(raw);
    return encrypted;
}

// Opens a database for reading without touching it or its folder.
std::string ImmutableUri(const fs::path& file) {
    const auto generic = fs::absolute(file).lexically_normal().generic_u8string();
    std::string uri = "file:";
    if (generic.size() >= 2 && generic[1] == u8':') uri += "///";   // Windows drive letter
    for (const unsigned char c : generic) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || c == ':';
        if (plain) { uri.push_back(char(c)); continue; }
        char escaped[4]; std::snprintf(escaped, sizeof escaped, "%%%02X", unsigned(c));
        uri += escaped;
    }
    return uri + "?mode=ro&immutable=1";
}
bool WalletFileEncryptedInPlace(const fs::path& file) {
    Db db;
    if (sqlite3_open_v2(ImmutableUri(file).c_str(), &db.raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK)
        return false;   // the registry's flag stands; the copy is checked for readability when adopting
    return WalletFileEncrypted(db.raw);
}

// Private accounts in the wallet file itself. Rows that only its write-ahead
// log holds (a node that was killed) are not seen here.
bool WalletFileHasPrivateAccountsInPlace(const fs::path& file) {
    Db db;
    Statement rows;
    return sqlite3_open_v2(ImmutableUri(file).c_str(), &db.raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK &&
        sqlite3_prepare_v2(db.raw, "SELECT 1 FROM orchard_wallet_snapshots LIMIT 1", -1, &rows.raw, nullptr) == SQLITE_OK &&
        sqlite3_step(rows.raw) == SQLITE_ROW;
}

struct RegistryRow {
    int64_t id = 0;
    std::string name, path;
    bool encrypted = false;
    bool empty = false;   // a row the node wrote without ever creating a file for it
};
// The name an older node stored a wallet under: only ASCII letters, digits,
// space, '_' and '-', trimmed, runs of spaces collapsed, at most 64 bytes,
// reserved Windows names given a trailing '_'. A wallet named with other
// letters was stored under this cleaned name, and the node also left a second
// registry row under the name as typed, with no file behind it.
std::string OlderStoredName(const std::string& typed) {
    std::string kept;
    for (const unsigned char c : typed)
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' || c == '-')
            kept.push_back(char(c));
    const auto first = kept.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    kept = kept.substr(first, kept.find_last_not_of(' ') - first + 1);
    std::string out;
    for (const char c : kept)
        if (c != ' ' || out.empty() || out.back() != ' ') out.push_back(c);
    if (out.size() > 64) out.resize(64);
    std::string upper = out;
    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return char(std::toupper(c)); });
    for (const char* reserved : {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7",
                                 "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"})
        if (upper == reserved) { out += "_"; break; }
    return out;
}

// Reads the wallet list from a registry database the caller owns (a copy, or
// a file opened read-only with no sidecars to replay).
std::vector<RegistryRow> ReadRegistry(sqlite3* db) {
    Statement table;
    if (sqlite3_prepare_v2(db, "SELECT id,name,path,encrypted FROM wallets ORDER BY id", -1,
                           &table.raw, nullptr) != SQLITE_OK)
        Refuse("source_registry_unknown");
    std::vector<RegistryRow> rows;
    for (;;) {
        const int step = sqlite3_step(table.raw);
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) Refuse("source_registry_unreadable");
        RegistryRow row;
        row.id = sqlite3_column_int64(table.raw, 0);
        const auto* name = sqlite3_column_text(table.raw, 1);
        const auto* path = sqlite3_column_text(table.raw, 2);
        if (!name || !path) Refuse("source_registry_unknown");
        row.name = reinterpret_cast<const char*>(name);
        row.path = reinterpret_cast<const char*>(path);
        row.encrypted = sqlite3_column_int(table.raw, 3) != 0;
        rows.push_back(std::move(row));
    }
    return rows;
}

// Forces a file's bytes, or a folder's list of names, to the disk. Without
// this a power cut shortly after "complete" could leave short or empty
// copies behind a marker that says the copy finished.
void SyncFile(const fs::path& file) {
#ifdef _WIN32
    const int fd = ::_wopen(file.c_str(), _O_RDWR | _O_BINARY);
    if (fd < 0 || ::_commit(fd) != 0) { if (fd >= 0) ::_close(fd); Refuse("copy_failed", Utf8(file.filename())); }
    ::_close(fd);
#else
    const int fd = ::open(file.c_str(), O_RDONLY);
    if (fd < 0 || ::fsync(fd) != 0) { if (fd >= 0) ::close(fd); Refuse("copy_failed", Utf8(file.filename())); }
    ::close(fd);
#endif
}
void SyncDir(const fs::path& dir) {
#ifndef _WIN32   // Windows has no handle-based folder flush; NTFS journals renames
    const int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd < 0 || ::fsync(fd) != 0) { if (fd >= 0) ::close(fd); Refuse("copy_failed", Utf8(dir.filename())); }
    ::close(fd);
#else
    (void)dir;
#endif
}
void SyncTree(const fs::path& root) {
    std::error_code error;
    for (const auto& entry : fs::recursive_directory_iterator(root, error)) {
        if (entry.is_regular_file()) SyncFile(entry.path());
        else if (entry.is_directory()) SyncDir(entry.path());
    }
    if (error) Refuse("copy_failed", Utf8(root.filename()));
    SyncDir(root);
}

void CopyExact(const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::copy_file(from, to, fs::copy_options::none, error);
    if (error) Refuse("copy_failed", Utf8(from.filename()));
}
// Copies a database and whichever sidecars exist, then proves each copy is
// byte-identical to its source.
void CopyFamily(const fs::path& from_db, const fs::path& to_db) {
    for (const auto* suffix : kSidecars) {
        auto from = from_db, to = to_db; from += suffix; to += suffix;
        if (!Exists(from)) continue;
        if (IsLink(from)) Refuse("source_linked_path", Utf8(from.filename()));
        CopyExact(from, to);
        std::ifstream a(from, std::ios::binary), b(to, std::ios::binary);
        if (!a || !b) Refuse("verify_failed", Utf8(from.filename()));
        std::vector<char> x(1 << 16), y(1 << 16);
        for (;;) {
            a.read(x.data(), std::streamsize(x.size()));
            b.read(y.data(), std::streamsize(y.size()));
            if (a.gcount() != b.gcount() ||
                !std::equal(x.begin(), x.begin() + a.gcount(), y.begin()))
                Refuse("verify_failed", Utf8(from.filename()));
            if (a.gcount() == 0) break;
        }
    }
}
// SQLite takes file names as UTF-8 on every platform. path::string() is the
// ANSI code page on Windows, which SQLite misreads for any non-ASCII letter
// (a profile folder with an accented name made every copy fail to verify).
std::string SqliteFileName(const fs::path& file) { return Utf8(file); }
// Folds a copied database's write-ahead log into the copy and checks it.
void SettleCopy(const fs::path& db_path, sqlite3** keep = nullptr) {
    Db db;
    if (sqlite3_open_v2(SqliteFileName(db_path).c_str(), &db.raw, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
        Refuse("verify_failed", Utf8(db_path.filename()));
    Statement check;
    if (sqlite3_exec(db.raw, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db.raw, "PRAGMA quick_check", -1, &check.raw, nullptr) != SQLITE_OK ||
        sqlite3_step(check.raw) != SQLITE_ROW)
        Refuse("verify_failed", Utf8(db_path.filename()));
    const auto* verdict = sqlite3_column_text(check.raw, 0);
    if (!verdict || std::string(reinterpret_cast<const char*>(verdict)) != "ok")
        Refuse("verify_failed", Utf8(db_path.filename()));
    if (keep) { *keep = db.raw; db.raw = nullptr; }
}

// Completion covers a wallet AND the wallet index in its original folder.
// Adoption copies only the wallet. Require the normal checked history replay
// to certify the new index before exposing balances or authorizing spends.
// Keep the old receipt, delivery identity, account catalog and pending spends.
// This runs only on the unpublished, checkpointed copy.
void RequireNewIndexCoverage(sqlite3* db, const std::string& name) {
    const auto fail = [&] { Refuse("verify_failed", name); };
    if (sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK) fail();
    const char* column = nullptr;
    {
        Statement fields;
        if (sqlite3_prepare_v2(db, "PRAGMA main.table_info(wallet_meta)", -1, &fields.raw, nullptr) != SQLITE_OK)
            fail();
        int rc;
        while ((rc = sqlite3_step(fields.raw)) == SQLITE_ROW) {
            const auto* field = reinterpret_cast<const char*>(sqlite3_column_text(fields.raw, 1));
            if (!field) fail();
            for (const auto* marker : {"runtime_native_v3_state_v1", "runtime_legacy_transparent_state_v1"}) {
                if (sqlite3_stricmp(field, marker) != 0) continue;
                if (column) fail();
                column = marker;
            }
        }
        if (rc != SQLITE_DONE) fail();
    }
    if (!column) return;
    // Reject indirect writes. A staged wallet must never run a trigger in
    // response to this transition.
    if (sqlite3_set_authorizer(db, [](void*, int op, const char*, const char*, const char*, const char* via) {
            return !via && (op == SQLITE_UPDATE || op == SQLITE_READ) ? SQLITE_OK : SQLITE_DENY;
        }, nullptr) != SQLITE_OK) fail();
    const std::string update = std::string("UPDATE main.wallet_meta SET ") + column +
        "='pending' WHERE id=1 AND " + column + "='complete' COLLATE BINARY";
    if (sqlite3_exec(db, update.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK ||
        sqlite3_changes(db) > 1 || sqlite3_set_authorizer(db, nullptr, nullptr) != SQLITE_OK ||
        sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr) != SQLITE_OK)
        fail();
}

fs::path WalletFile(const fs::path& datadir, const std::string& name) {
    return datadir / "wallets" / wallet::Utf8Path("wallet_" + name + ".db");
}
fs::path P2mrFile(const fs::path& datadir, const std::string& name) {
    return datadir / "wallets" / wallet::Utf8Path("v7_p2mr_" + name + ".sqlite");
}
// The retired shielded pool's per-wallet note store. Wallets created before
// Orchard have one beside the wallet database.
fs::path NotesFile(const fs::path& datadir, const std::string& name) {
    return datadir / "wallets" / wallet::Utf8Path("shielded_notes_" + name + ".sqlite");
}
// A wallet's optional side stores, copied with it when present.
std::vector<fs::path> SideStores(const fs::path& datadir, const std::string& name) {
    return {P2mrFile(datadir, name), NotesFile(datadir, name)};
}
fs::path MarkerFile(const fs::path& datadir) { return datadir / kRecoveryTargetMarker; }

struct Marker {
    std::string state, source;
    // The old folder's registry rows ("<id> <name>", sorted) when the copy was
    // made. Absent in a marker written before this list existed.
    bool has_wallets = false;
    std::vector<std::string> wallets;
};
Marker ReadMarker(const fs::path& datadir) {
    Marker marker;
    std::ifstream in(MarkerFile(datadir));
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("state=", 0) == 0) marker.state = line.substr(6);
        if (line.rfind("source=", 0) == 0) marker.source = line.substr(7);
        if (line.rfind("wallets=", 0) == 0) marker.has_wallets = true;
        if (line.rfind("wallet=", 0) == 0) marker.wallets.push_back(line.substr(7));
    }
    return marker;
}
void WriteMarker(const fs::path& datadir, const std::string& state, const fs::path& source,
                 const std::vector<std::string>& wallets) {
    const auto temp = datadir / (std::string(kRecoveryTargetMarker) + ".tmp");
    {
        std::ofstream out(temp, std::ios::trunc);
        out << "wallet_recovery_target_version=1\nstate=" << state << "\nsource=" << Utf8(source) << '\n';
        out << "wallets=" << wallets.size() << '\n';
        for (const auto& wallet : wallets) out << "wallet=" << wallet << '\n';
        out.flush();
        if (!out) Refuse("target_not_writable", kRecoveryTargetMarker);
    }
    SyncFile(temp);
    std::error_code error;
    fs::rename(temp, MarkerFile(datadir), error);
    if (error) Refuse("target_not_writable", kRecoveryTargetMarker);
    SyncDir(datadir);
}

bool HasWalletMaterial(const fs::path& datadir) {
    for (const auto* suffix : kSidecars) {
        auto registry = datadir / "wallet_registry.db"; registry += suffix;
        if (Exists(registry)) return true;
    }
    std::error_code error;
    for (const char* name : {"wallets", "hd_wallet"}) {
        const auto dir = datadir / name;
        if (!fs::is_directory(dir, error) || error) { if (Exists(dir)) return true; error.clear(); continue; }
        if (fs::directory_iterator(dir, error) != fs::directory_iterator() || error) return true;
    }
    return false;
}
// Files directly inside a folder (the data-folder-wide seed store has no subfolders).
// Subfolders are included: the node keeps backups of an imported seed file in
// hd_wallet/backups/. Links and anything that is not a file or folder refuse.
std::vector<fs::path> PlainFiles(const fs::path& dir) {
    std::vector<fs::path> files;
    std::error_code error;
    if (!fs::is_directory(dir, error) || error) return files;
    for (const auto& entry : fs::directory_iterator(dir, error)) {
        if (IsLink(entry.path())) Refuse("source_linked_path", Utf8(entry.path().filename()));
        std::error_code kind;
        if (entry.is_directory(kind) && !kind) {
            for (auto& file : PlainFiles(entry.path())) files.push_back(std::move(file));
            continue;
        }
        if (!entry.is_regular_file()) Refuse("source_unregistered_wallet_file", Utf8(dir.filename() / entry.path().filename()));
        files.push_back(entry.path());
    }
    if (error) Refuse("source_registry_unreadable", Utf8(dir.filename()));
    std::sort(files.begin(), files.end());
    return files;
}
// The wallet a side-store file belongs to ("v7_p2mr_<name>.sqlite" or
// "shielded_notes_<name>.sqlite", with or without a sidecar suffix); empty
// for any other file name.
std::string SideStoreOwner(const std::string& file_name) {
    for (const char* prefix : {"v7_p2mr_", "shielded_notes_"})
        for (const auto* suffix : kSidecars) {
            const std::string head = prefix, tail = std::string(".sqlite") + suffix;
            if (file_name.size() > head.size() + tail.size() && file_name.rfind(head, 0) == 0 &&
                file_name.compare(file_name.size() - tail.size(), tail.size(), tail) == 0)
                return file_name.substr(head.size(), file_name.size() - head.size() - tail.size());
        }
    return {};
}
using wallet::IsSetAsideCompanion;  // the exact names; see wallet/wallet_store_files.h
// Imported descriptor wallets keep their own database beside the others.
bool IsDescriptorStore(const fs::path& file) {
    const auto name = Utf8(file.filename());
    for (const auto* suffix : kSidecars) {
        const std::string tail = std::string(".db") + suffix;
        if (name.rfind("descriptor_", 0) == 0 && name.size() > 11 + tail.size() &&
            name.compare(name.size() - tail.size(), tail.size(), tail) == 0) return true;
    }
    return false;
}

// The folder a marker names and the one given now: the same place even when
// spelled differently (a trailing separator, a relative path, a linked parent).
bool SameFolder(const std::string& recorded, const fs::path& now) {
    if (recorded == Utf8(now)) return true;
    std::error_code error;
    const fs::path then = wallet::Utf8Path(recorded);
    if (fs::equivalent(then, now, error) && !error) return true;
    error.clear();
    const auto a = fs::weakly_canonical(then, error);
    if (error) return false;
    const auto b = fs::weakly_canonical(now, error);
    return !error && a == b;
}

bool IsSameOrInside(const fs::path& inner, const fs::path& outer);

struct Plan;
std::vector<std::string> MarkerWallets(const Plan& plan);

struct Plan {
    fs::path source, target;
    std::vector<RegistryRow> rows;
    std::vector<fs::path> seed_files;        // source/hd_wallet/*
    std::vector<fs::path> descriptor_files;  // source/wallets/descriptor_*.db and sidecars
    AdoptionReport report;
};

// Even read-only SQLite connections can create shared-memory sidecars.
// Both discovery and adoption examine the same private, settled copy.
template <class Read>
auto ReadRegistryCopy(const fs::path& registry, Read read) {
    const auto scratch = PrivateScratch();
    struct Cleanup { fs::path dir; ~Cleanup() { std::error_code e; fs::remove_all(dir, e); } } cleanup{scratch};
    const auto copy = scratch / "wallet_registry.db";
    try { CopyFamily(registry, copy); }
    catch (const Refusal& refusal) {
        if (refusal.reason == "source_linked_path") throw;
        Refuse("source_registry_unreadable");
    }
    Db db;
    try { SettleCopy(copy, &db.raw); }
    catch (const Refusal&) { Refuse("source_registry_unreadable"); }
    return read(db.raw);
}

void Prepare(Plan& plan, const fs::path& source_in, const fs::path& target_in, uint64_t full_history_bytes) {
    plan.source = fs::absolute(source_in).lexically_normal();
    plan.target = fs::absolute(target_in).lexically_normal();
    auto& report = plan.report;
    report.target_free_bytes = FreeBytes(plan.target);

    // A line break in a path could write a second "state=" line into the marker.
    const auto has_control = [](const fs::path& path) {
        const auto text = Utf8(path);
        return std::any_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
    };
    if (has_control(plan.source)) Refuse("source_missing");
    if (has_control(plan.target)) Refuse("target_not_writable");

    std::error_code error;
    if (!fs::is_directory(plan.source, error) || error) Refuse("source_missing");
    if (IsLink(plan.source)) Refuse("source_linked_path");
    if (Exists(plan.target) && IsLink(plan.target)) Refuse("target_linked_path");
    if (const auto conflict = AdoptionPathConflict(plan.source, plan.target); !conflict.empty()) Refuse(conflict);
    // An old folder that never moved its seed into the seed store keeps it in
    // this file. It is not understood here, so it is not left behind silently.
    if (Exists(plan.source / "wallet.conf")) Refuse("source_has_legacy_seed_file");
    // Names the node itself treats as wallet or key material at the top of a
    // data folder (very old wallet stores, an escrow mediator's key). No
    // current version writes them, so they are not understood here, and a
    // folder that has one is not copied as if it had none.
    for (const char* name : {"wallet.dat", "wallet.db", "mediator_key.dat"})
        if (Exists(plan.source / name)) Refuse("source_unregistered_wallet_file", name);

    const auto registry = plan.source / "wallet_registry.db";
    if (!Exists(registry)) Refuse("source_registry_missing");
    if (IsLink(registry) || IsLink(plan.source / "wallets")) Refuse("source_linked_path");

    plan.rows = ReadRegistryCopy(registry, ReadRegistry);
    if (plan.rows.empty()) Refuse("source_no_wallets");

    std::set<fs::path> expected;
    for (auto& row : plan.rows) {
        if (!SafeName(row.name)) Refuse("source_wallet_name_unsafe", row.name);
        const auto file = WalletFile(plan.source, row.name);
        const auto p2mr = P2mrFile(plan.source, row.name);
        const auto notes = NotesFile(plan.source, row.name);
        if (!Exists(file)) {
            // Passed over only with that bug's exact signature: the wallet
            // really is there under the older cleaned name (its own row and
            // its file), and nothing at all exists under this row's name.
            // Any other row without its file is a missing wallet.
            const auto stored = OlderStoredName(row.name);
            const bool sibling = !stored.empty() && stored != row.name && Exists(WalletFile(plan.source, stored)) &&
                std::any_of(plan.rows.begin(), plan.rows.end(), [&](const RegistryRow& other) { return other.name == stored; });
            if (!sibling || FamilyBytes(file) || Exists(p2mr) || Exists(notes))
                Refuse("source_wallet_file_missing", row.name);
            row.empty = true; ++report.empty_rows;
            continue;
        }
        for (const auto& db : {file, p2mr, notes})
            for (const auto* suffix : kSidecars) {
                auto part = db; part += suffix;
                if (Exists(part) && IsLink(part)) Refuse("source_linked_path", Utf8(part.filename()));
                expected.insert(part);
            }
        AdoptionWallet wallet;
        wallet.id = row.id; wallet.name = row.name;
        // The registry's flag can be stale (seen on a real folder: registry 0,
        // wallet encrypted). The wallet file is the authority. It is read in
        // place through SQLite's immutable mode: no lock, no sidecar file, no
        // write, and no copy of key material anywhere (a copy in the temporary
        // folder could be left behind if this process were killed).
        wallet.encrypted = row.encrypted || WalletFileEncryptedInPlace(file);
        wallet.has_p2mr_store = Exists(p2mr);
        wallet.has_notes_store = Exists(notes);
        wallet.has_private_accounts = WalletFileHasPrivateAccountsInPlace(file);
        wallet.bytes = FamilyBytes(file) + FamilyBytes(p2mr) + FamilyBytes(notes);
        report.wallets.push_back(std::move(wallet));
    }
    // A wallet file the registry does not list may hold money nobody would be
    // told about. Refuse instead of leaving it behind silently.
    for (const auto& entry : fs::directory_iterator(plan.source / "wallets", error)) {
        if (expected.count(entry.path())) continue;
        if (IsDescriptorStore(entry.path())) {
            if (IsLink(entry.path())) Refuse("source_linked_path", Utf8(entry.path().filename()));
            plan.descriptor_files.push_back(entry.path());
            continue;
        }
        // Deleting a wallet removes its database and registry row but leaves
        // its side stores. With no wallet database and no row they belong to
        // no wallet any more. They stay in the old folder and are not copied:
        // a new wallet under the same name must never take them over.
        const auto owner = SideStoreOwner(Utf8(entry.path().filename()));
        if (!owner.empty() && !FamilyBytes(WalletFile(plan.source, owner)) && !Exists(WalletFile(plan.source, owner)) &&
            std::none_of(plan.rows.begin(), plan.rows.end(), [&](const RegistryRow& row) { return row.name == owner; })) {
            ++report.left_behind;
            continue;
        }
        // Kept by a node beside a wallet it trimmed to its chain. The wallet
        // itself is what gets copied; these stay in the old folder.
        if (IsSetAsideCompanion(Utf8(entry.path().filename()))) {
            if (IsLink(entry.path())) Refuse("source_linked_path", Utf8(entry.path().filename()));
            std::error_code kind;
            if (fs::is_regular_file(entry.path(), kind) && !kind) {
                ++report.left_behind;
                continue;
            }
        }
        // Stores a node moved aside when a wallet was deleted or its name reused.
        std::error_code kind;
        if (entry.path().filename() == "leftover" && !IsLink(entry.path()) && fs::is_directory(entry.path(), kind) && !kind) {
            ++report.left_behind;
            continue;
        }
        Refuse("source_unregistered_wallet_file", Utf8(entry.path().filename()));
    }
    if (error) Refuse("source_registry_unreadable", "wallets");
    if (report.wallets.empty()) Refuse("source_no_wallets");
    std::sort(plan.descriptor_files.begin(), plan.descriptor_files.end());
    report.descriptor_files = plan.descriptor_files.size();

    // The data-folder-wide seed (hd_wallet/). A new folder without it would
    // silently be given a brand-new seed, so it travels with the wallets.
    if (IsLink(plan.source / "hd_wallet")) Refuse("source_linked_path", "hd_wallet");
    plan.seed_files = PlainFiles(plan.source / "hd_wallet");
    report.has_hd_seed = !plan.seed_files.empty();

    // Swap secrets live only in their own files and cannot be re-derived. A
    // swap in flight could not be claimed or refunded from the new folder, so
    // a folder with swap files is not moved by this command.
    {
        std::error_code swaps_error;
        const auto swaps = plan.source / "swaps";
        if (Exists(swaps)) {
            if (!fs::is_directory(swaps, swaps_error) || swaps_error) Refuse("source_has_swaps");
            // The Bitcoin header cache is public data any node downloads
            // again; everything else here may be a swap's own secret.
            for (const auto& entry : fs::directory_iterator(swaps, swaps_error))
                if (entry.path().filename() != "btc_headers.bin") Refuse("source_has_swaps");
            if (swaps_error) Refuse("source_has_swaps");
        }
    }
    // A pool operator's ledger records payouts still owed to miners. That is
    // money state this command does not understand, so it does not move it
    // and does not leave it behind silently either.
    if (Exists(plan.source / "pool" / "pool_accounting.sqlite")) Refuse("source_has_pool_ledger");

    // A chain database that was really created (RocksDB writes CURRENT), not
    // an empty folder, which would wrongly waive the room the chain needs.
    report.target_has_chain = Exists(plan.target / "blockchain" / "chaindb" / "CURRENT");
    const auto marker = ReadMarker(plan.target);
    report.recovery_target = !marker.state.empty();
    uint64_t wallet_bytes = FamilyBytes(registry);
    for (const auto& wallet : report.wallets) wallet_bytes += wallet.bytes;
    for (const auto& file : plan.seed_files) wallet_bytes += FileBytes(file);
    for (const auto& file : plan.descriptor_files) wallet_bytes += FileBytes(file);
    // Twice the wallet bytes: the staged copies and the settled files.
    report.required_free_bytes = wallet_bytes * 2 + (report.target_has_chain ? 0 : full_history_bytes);

    if (marker.state == "complete") {
        if (!SameFolder(marker.source, plan.source)) Refuse("target_other_source");
        // The same place, but not the wallets that were copied: another disk
        // at the same mount point, a restored backup, a wallet added since.
        // Saying "already copied" would leave those wallets behind unnoticed.
        if (marker.has_wallets && marker.wallets != MarkerWallets(plan)) Refuse("source_changed");
        report.already_adopted = true;
        return;
    }
    if (marker.state.empty() && HasWalletMaterial(plan.target)) Refuse("target_has_wallets");
    if (!marker.state.empty() && !SameFolder(marker.source, plan.source)) Refuse("target_other_source");
    if (report.target_free_bytes < report.required_free_bytes) Refuse("target_insufficient_space");
}

bool IsSameOrInside(const fs::path& inner, const fs::path& outer) {
    // Walk up from `inner`: any existing ancestor that is the same folder as
    // `outer` (whatever its spelling, letter case or links) settles it.
    const auto walk = [&](fs::path at) {
        std::error_code error;
        for (;; at = at.parent_path()) {
            if (fs::exists(at, error) && !error && fs::equivalent(at, outer, error) && !error) return true;
            error.clear();
            if (!at.has_relative_path() || at == at.parent_path()) return false;
        }
    };
    // Twice: as written, and from where the path really leads. A link part
    // way along (links/sub -> old/extra, target links/sub/new) has no written
    // ancestor inside `outer`, but its real location does.
    if (walk(fs::absolute(inner).lexically_normal())) return true;
    std::error_code error;
    const auto real = fs::weakly_canonical(fs::absolute(inner), error);
    return !error && walk(real);
}

std::vector<std::string> MarkerWallets(const Plan& plan) {
    std::vector<std::string> wallets;
    for (const auto& row : plan.rows) wallets.push_back(std::to_string(row.id) + " " + row.name);
    std::sort(wallets.begin(), wallets.end());
    return wallets;
}

AdoptionReport Fail(Plan* plan, const Refusal& refusal, const fs::path& target) {
    AdoptionReport report = plan ? plan->report : AdoptionReport{};
    report.reason = refusal.reason;
    report.detail = refusal.detail;
    if (!report.target_free_bytes) report.target_free_bytes = FreeBytes(target);
    return report;
}
} // namespace

bool HasUnstampedShieldedRows(const fs::path& cache) {
    // Immutable readers cannot see journaled updates. Leave any such store
    // to normal startup, which can perform SQLite's own recovery under lock.
    for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
        auto companion = cache;
        companion += suffix;
        std::error_code error;
        const auto type = fs::symlink_status(companion, error).type();
        if (type != fs::file_type::not_found ||
            (error && error != std::errc::no_such_file_or_directory)) return false;
    }
    Db db;
    if (sqlite3_open_v2(ImmutableUri(cache).c_str(), &db.raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK ||
        sqlite3_db_readonly(db.raw, "main") != 1 ||
        sqlite3_db_config(db.raw, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK)
        throw std::runtime_error("Cannot inspect shielded history");
    Statement version;
    if (sqlite3_prepare_v2(db.raw, "PRAGMA user_version", -1, &version.raw, nullptr) != SQLITE_OK ||
        sqlite3_step(version.raw) != SQLITE_ROW || sqlite3_column_type(version.raw, 0) != SQLITE_INTEGER)
        throw std::runtime_error("Cannot read shielded history version");
    if (sqlite3_column_int64(version.raw, 0) != 0) return false;

    // Only a populated ordinary table qualifies. A failed read, a view or
    // a future schema must never be treated as evidence of an old store.
    Statement table;
    if (sqlite3_prepare_v2(db.raw, "SELECT 1 FROM sqlite_schema WHERE name='nullifiers' "
            "AND type='table' AND upper(sql) NOT LIKE '%VIRTUAL%'", -1, &table.raw, nullptr) != SQLITE_OK)
        throw std::runtime_error("Cannot inspect shielded history table");
    const int kind = sqlite3_step(table.raw);
    if (kind == SQLITE_DONE) return false;
    if (kind != SQLITE_ROW) throw std::runtime_error("Cannot determine shielded history schema");
    Statement rows;
    if (sqlite3_prepare_v2(db.raw, "SELECT nullifier,block_height FROM main.nullifiers LIMIT 1",
            -1, &rows.raw, nullptr) != SQLITE_OK)
        throw std::runtime_error("Cannot read shielded history table");
    const int result = sqlite3_step(rows.raw);
    if (result != SQLITE_ROW && result != SQLITE_DONE)
        throw std::runtime_error("Cannot determine whether shielded history is populated");
    return result == SQLITE_ROW;
}

bool WalletRegistryHasRows(const fs::path& registry) {
    try {
        return ReadRegistryCopy(registry, [](sqlite3* db) {
            Statement query;
            if (sqlite3_prepare_v2(db, "SELECT 1 FROM wallets LIMIT 1", -1, &query.raw, nullptr) != SQLITE_OK)
                Refuse("source_registry_unknown");
            const int step = sqlite3_step(query.raw);
            if (step == SQLITE_ROW) return true;
            if (step != SQLITE_DONE) Refuse("source_registry_unreadable");
            // A different schema must never be treated as a known empty wallet set.
            return !ReadRegistry(db).empty();
        });
    } catch (const Refusal&) {
        throw std::runtime_error("Wallet registry cannot be verified");
    }
}

std::string AdoptionPathConflict(const fs::path& source_in, const fs::path& target_in) {
    const auto source = fs::absolute(source_in).lexically_normal();
    const auto target = fs::absolute(target_in).lexically_normal();
    std::error_code error;
    if (source == target || (fs::equivalent(source, target, error) && !error)) return "source_is_target";
    if (!fs::is_directory(source, error) || error) return {};   // reported as source_missing
    if (IsSameOrInside(target, source)) return "target_inside_source";
    error.clear();
    if (fs::exists(target, error) && !error && IsSameOrInside(source, target)) return "source_inside_target";
    return {};
}

AdoptionReport InspectWalletAdoption(const fs::path& source, const fs::path& target, uint64_t full_history_bytes) {
    Plan plan;
    try { Prepare(plan, source, target, full_history_bytes); return plan.report; }
    catch (const Refusal& refusal) { return Fail(&plan, refusal, target); }
    catch (const std::exception&) { return Fail(&plan, Refusal{"source_registry_unreadable", {}}, target); }
}

AdoptionReport AdoptWallets(const fs::path& source, const fs::path& target, uint64_t full_history_bytes) {
    Plan plan;
    // What a failure has to undo. Until the copies are published nothing in
    // the new folder but the staging folder and the marker has been touched,
    // so a failed copy puts both back and the folder is as it was: a folder
    // with a chain still starts, and no partial wallet copy is left lying.
    bool marker_was_absent = false, staged = false, publishing = false;
    const auto undo_unpublished = [&] {
        if (!staged || publishing) return;
        std::error_code error;
        fs::remove_all(plan.target / kStaging, error);
        if (marker_was_absent) {
            fs::remove(MarkerFile(plan.target), error);
            fs::remove(plan.target / (std::string(kRecoveryTargetMarker) + ".tmp"), error);
        }
    };
    try {
        Prepare(plan, source, target, full_history_bytes);
        if (plan.report.already_adopted) return plan.report;
        std::error_code error;
        fs::create_directories(plan.target, error);
        if (error) Refuse("target_not_writable");
        marker_was_absent = !Exists(MarkerFile(plan.target));
        // From here until "complete" the folder is unfinished: a node must not
        // start in it, and a second run starts over.
        WriteMarker(plan.target, "unfinished", plan.source, MarkerWallets(plan));
        staged = true;
        const auto staging = plan.target / kStaging;
        fs::remove_all(staging, error);   // only ever this command's own folder
        fs::create_directories(staging / "wallets", error);
        if (error) Refuse("target_not_writable");

        CopyFamily(plan.source / "wallet_registry.db", staging / "wallet_registry.db");
        for (const auto& row : plan.rows) {
            if (row.empty) continue;
            CopyFamily(WalletFile(plan.source, row.name), WalletFile(staging, row.name));
            const auto from = SideStores(plan.source, row.name), to = SideStores(staging, row.name);
            for (size_t i = 0; i < from.size(); ++i)
                if (Exists(from[i])) CopyFamily(from[i], to[i]);
        }
        // Stores copied byte for byte and never opened here: the seed store and
        // imported descriptor wallets.
        const auto copy_plain = [](const fs::path& from, const fs::path& to) {
            CopyExact(from, to);
            if (FileBytes(from) != FileBytes(to)) Refuse("verify_failed", Utf8(from.filename()));
            std::ifstream a(from, std::ios::binary), b(to, std::ios::binary);
            if (!a || !b || !std::equal(std::istreambuf_iterator<char>(a), std::istreambuf_iterator<char>(),
                                        std::istreambuf_iterator<char>(b)))
                Refuse("verify_failed", Utf8(from.filename()));
        };
        for (const auto& file : plan.descriptor_files) copy_plain(file, staging / "wallets" / file.filename());
        if (!plan.seed_files.empty()) {
            fs::create_directories(staging / "hd_wallet", error);
            if (error) Refuse("target_not_writable");
            for (const auto& file : plan.seed_files) {
                const auto to = staging / "hd_wallet" / file.lexically_relative(plan.source / "hd_wallet");
                fs::create_directories(to.parent_path(), error);
                if (error) Refuse("target_not_writable");
                copy_plain(file, to);
            }
        }
        // Settle the copies (never the sources) and point the copied registry
        // at the copied wallet files.
        size_t copied = 0;
        for (const auto& row : plan.rows) {
            if (row.empty) continue;
            {
                // The settled copy is the authority on whether the wallet is
                // locked: reading the old file in place cannot see a setting
                // that is still only in its write-ahead log.
                Db settled;
                SettleCopy(WalletFile(staging, row.name), &settled.raw);
                if (copied < plan.report.wallets.size() && WalletFileEncrypted(settled.raw))
                    plan.report.wallets[copied].encrypted = true;
                RequireNewIndexCoverage(settled.raw, Utf8(WalletFile(staging, row.name).filename()));
            }
            ++copied;
            for (const auto& store : SideStores(staging, row.name))
                if (Exists(store)) SettleCopy(store);
        }
        {
            Db registry;
            SettleCopy(staging / "wallet_registry.db", &registry.raw);
            if (sqlite3_exec(registry.raw, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK)
                Refuse("copy_failed", "wallet_registry.db");
            for (const auto& row : plan.rows) {
                Statement update;
                const auto path = Utf8(WalletFile(plan.target, row.name));
                if (sqlite3_prepare_v2(registry.raw, "UPDATE wallets SET path=? WHERE id=? AND name=?", -1,
                                       &update.raw, nullptr) != SQLITE_OK ||
                    sqlite3_bind_text(update.raw, 1, path.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
                    sqlite3_bind_int64(update.raw, 2, row.id) != SQLITE_OK ||
                    sqlite3_bind_text(update.raw, 3, row.name.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
                    sqlite3_step(update.raw) != SQLITE_DONE || sqlite3_changes(registry.raw) != 1)
                    Refuse("copy_failed", "wallet_registry.db");
            }
            if (sqlite3_exec(registry.raw, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK ||
                sqlite3_exec(registry.raw, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr) != SQLITE_OK)
                Refuse("copy_failed", "wallet_registry.db");
            // No copied registry row may still name a file outside the target.
            for (const auto& row : ReadRegistry(registry.raw))
                if (wallet::Utf8Path(row.path).lexically_normal() != WalletFile(plan.target, row.name).lexically_normal())
                    Refuse("verify_failed", row.name);
        }
        // Everything staged is forced to disk before any of it is published.
        SyncTree(staging);
        // Wallet files already in the new folder can only be what an earlier
        // run published before it was cut short, or something put there by
        // hand since. Nothing is deleted: they are set aside inside the folder.
        publishing = true;
        {
            fs::path aside;
            const auto set_aside = [&](const fs::path& item) {
                if (!Exists(item)) return;
                if (aside.empty()) {
                    for (int n = 1; n <= 10000 && aside.empty(); ++n) {
                        auto candidate = plan.target / ("wallet-files-set-aside-" + std::to_string(n));
                        if (!Exists(candidate) && fs::create_directory(candidate, error) && !error) aside = candidate;
                        error.clear();
                    }
                    if (aside.empty()) Refuse("target_not_writable", "wallet-files-set-aside");
                }
                fs::rename(item, aside / item.filename(), error);
                if (error) Refuse("copy_failed", Utf8(item.filename()));
            };
            set_aside(plan.target / "wallets");
            set_aside(plan.target / "hd_wallet");
            for (const auto* suffix : kSidecars) {
                auto registry = plan.target / "wallet_registry.db"; registry += suffix;
                set_aside(registry);
            }
        }
        // Publish: same volume, so each rename is atomic.
        fs::rename(staging / "wallets", plan.target / "wallets", error);
        if (error) Refuse("copy_failed", "wallets");
        if (Exists(staging / "hd_wallet")) {
            fs::rename(staging / "hd_wallet", plan.target / "hd_wallet", error);
            if (error) Refuse("copy_failed", "hd_wallet");
        }
        for (const auto* suffix : kSidecars) {
            auto from = staging / "wallet_registry.db", to = plan.target / "wallet_registry.db";
            from += suffix; to += suffix;
            if (!Exists(from)) continue;
            fs::rename(from, to, error);
            if (error) Refuse("copy_failed", "wallet_registry.db");
        }
        fs::remove_all(staging, error);
        SyncDir(plan.target);
        WriteMarker(plan.target, "complete", plan.source, MarkerWallets(plan));
        plan.report.recovery_target = true;
        return plan.report;
    } catch (const Refusal& refusal) {
        undo_unpublished();
        return Fail(&plan, refusal, target);
    } catch (const std::exception&) {
        undo_unpublished();
        return Fail(&plan, Refusal{"copy_failed", {}}, target);
    }
}

std::string RecoveryTargetState(const fs::path& datadir) {
    const auto marker = ReadMarker(datadir);
    if (marker.state.empty()) {
        // Only "there is no such file" means no marker. A marker that cannot
        // be examined (permissions, an I/O error) is treated as unfinished.
        std::error_code error;
        const auto status = fs::symlink_status(MarkerFile(datadir), error);
        if (error && error != std::errc::no_such_file_or_directory && error != std::errc::not_a_directory)
            return "unfinished";
        return status.type() != fs::file_type::not_found && status.type() != fs::file_type::none ? "unfinished" : "";
    }
    return marker.state == "complete" ? "complete" : "unfinished";
}

void PrintAdoptionReport(std::ostream& out, const AdoptionReport& report, bool adopted) {
    out << "adopt_wallets_status_version=1\n";
    out << "result=" << (!report.Ok() ? "refused" : report.already_adopted ? "already_adopted"
                         : adopted ? "adopted" : "ready") << '\n';
    if (!report.Ok()) {
        out << "reason=" << report.reason << '\n';
        if (!report.detail.empty()) out << "detail=" << report.detail << '\n';
    }
    out << "recovery_target=" << (report.recovery_target ? 1 : 0) << '\n';
    out << "target_has_chain=" << (report.target_has_chain ? 1 : 0) << '\n';
    out << "required_free_bytes=" << report.required_free_bytes << '\n';
    out << "target_free_bytes=" << report.target_free_bytes << '\n';
    out << "hd_seed=" << (report.has_hd_seed ? 1 : 0) << '\n';
    out << "descriptor_files=" << report.descriptor_files << '\n';
    out << "empty_rows=" << report.empty_rows << '\n';
    out << "left_behind=" << report.left_behind << '\n';
    out << "wallet_count=" << report.wallets.size() << '\n';
    for (const auto& wallet : report.wallets)
        out << "wallet=" << wallet.id << " locked=" << (wallet.encrypted ? 1 : 0)
            << " p2mr=" << (wallet.has_p2mr_store ? 1 : 0) << " notes=" << (wallet.has_notes_store ? 1 : 0)
            << " bytes=" << wallet.bytes
            << " name=" << wallet.name << '\n';
}

} // namespace dinero::daemon
