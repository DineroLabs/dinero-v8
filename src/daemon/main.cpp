#if defined(DINERO_HAS_ORCHARD_BUILD_INFO) && DINERO_HAS_ORCHARD_BUILD_INFO
#include "orchard_backend_ffi.h"
#endif
#include "consensus/release_profile.h"
// Dinero Daemon - Clean Service Architecture
// Week 1 Migration: Using DaemonApp with dependency injection

#include "daemon/prebase_marker_refusal.h"
#include "daemon/regtest_pow_profile.h"
#include "daemon/daemon_app.h"
#include "common/logger.h"  // issue #224: requestLogReopen() for SIGHUP
#include "common/startup.h"
#include "daemon/db_repair.h"  // Database repair utility
#include "daemon/doctor/doctor_command.h"  // dinerod doctor subcommand
#include "daemon/datadir_guard.h"
#include "daemon/wallet_adoption.h"
#include "daemon/services/config_service.h"
#include "daemon/genesis_guard.h"  // Stale chain data detection
#include "storage/chain_db.h"
#include "storage/orchard_snapshot_base.h"
#include "storage/orchard_handoff_names.h"
#include "storage/orchard_storage_mode.h"
#include "wallet/wallet_index_v3_schema.h"
// NOTE: Stratum removed from dinerod - use separate dinero-stratum binary
#include "build/build_identity.h"
#include "consensus/chain_identity.h"
#include "consensus/chainparams.h"
#ifdef DINERO_SHIELDED_REGTEST_FORK
#include "consensus/dinero_shielded_profile.h"
#endif
#include "consensus/shielded/pedersen_generators.h"
#include "version_config.h"
#include <iostream>
#include <csignal>
#include <atomic>
#include <thread>
#include <chrono>
#include <string>
#include <vector>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <memory>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifndef _WIN32
#include <unistd.h>  // For fork(), setsid(), getppid()
#include <sys/types.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/event.h>
#include <sys/time.h>
#endif
#include <signal.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#endif

// Runtime P2P magic, set from chainparams (dinero::Params().magic) at
// daemon startup after SelectParams(). The locked per-chain values
// live in src/consensus/chainparams_impl.cpp — the single source of
// truth. NetworkMagic::{MAINNET,TESTNET,REGTEST} constants have been
// deleted; if you need a magic value, read dinero::Params().magic.
namespace p2p {
uint32_t g_magic = 0;  // Set at startup; never the literal default.
}

// Global flag for shutdown signal
// The start looks at the same flag, so a node that is still starting stops too.
static std::atomic<bool>& g_shutdown_requested = dinero::startup::g_stop_requested;

int RunDaemonMain(int argc, char* argv[], bool running_as_windows_service);

namespace {

using ShutdownClock = std::chrono::steady_clock;

void RequireUnlinkedMaintenancePath(const std::filesystem::path& path,
                                    bool directory, bool optional = false) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (optional && (error == std::errc::no_such_file_or_directory ||
                     (!error && status.type() == std::filesystem::file_type::not_found)))
        return;
    if (error || std::filesystem::is_symlink(status) ||
        (directory ? !std::filesystem::is_directory(status) :
                     !std::filesystem::is_regular_file(status)))
        throw std::runtime_error("Wallet index v3 upgrade refuses missing or linked path: " + path.string());
    if (!directory) {
        const auto links = std::filesystem::hard_link_count(path, error);
        if (error || links != 1)
            throw std::runtime_error("Wallet index v3 upgrade refuses hardlinked file: " + path.string());
    }
}

// Explicit, offline index maintenance. This runs with the native datadir
// guard held and while no DaemonApp exists: before either is constructed for
// the command-line form, and after the bootstrap pass has been destroyed when
// start-up converts a wallet recovery folder. No wallet, pool, RPC or network
// service can start here.
int RunOfflineWalletIndexV3Upgrade(const dinero::daemon::DatadirGuard& guard,
                                   int argc, char* argv[], bool status_only = false) {
    try {
        if (!guard.IsHeld())
            throw std::runtime_error("Wallet index v3 upgrade requires a locked datadir");
        dinero::ConfigService config;
        config.Set("datadir", guard.DataDir().string());
        std::string conf_path;
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--upgrade-wallet-index-v3" || arg == "--wallet-index-v3-status" ||
                arg == "--regtest" ||
                arg == "-regtest" || arg == "--testnet" || arg == "-testnet") continue;
            if (arg == "--datadir" || arg == "-datadir" ||
                arg == "--conf" || arg == "-conf") {
                if (++i >= argc || !argv[i] || !*argv[i] || argv[i][0] == '-')
                    throw std::runtime_error("Wallet index v3 upgrade option needs a path");
                if (arg == "--conf" || arg == "-conf") conf_path = argv[i];
                continue;
            }
            if (arg.starts_with("--datadir=") || arg.starts_with("-datadir=")) {
                if (arg.substr(arg.find('=') + 1).empty())
                    throw std::runtime_error("Wallet index v3 upgrade needs an explicit datadir");
                continue;
            }
            if (arg.starts_with("--conf=") || arg.starts_with("-conf=")) {
                conf_path = arg.substr(arg.find('=') + 1);
                if (conf_path.empty())
                    throw std::runtime_error("Wallet index v3 upgrade config path is empty");
                continue;
            }
            throw std::runtime_error("Wallet index v3 upgrade refuses unrelated option: " + arg);
        }
        if (!config.LoadConfigFile(conf_path.empty() ? config.DefaultConfigPath() : conf_path))
            throw std::runtime_error("Wallet index v3 upgrade cannot read config");
        const auto profile = config.GetString("sync-profile", "mac_fullblock");
        if (profile != "mac_fullblock" || config.GetBool("utreexo-stateless", false) ||
            !config.GetBool("storage.archival", true) ||
            !config.GetString("storage.prune_target", "").empty())
            throw std::runtime_error("Wallet index v3 upgrade requires full archival profile without pruning");

        const auto blockchain = guard.DataDir() / "blockchain";
        const auto chain_path = blockchain / "chaindb";
        const auto index_path = blockchain / "utxo";
        // The datadir guard pins the root, not its descendants. A linked
        // index or SQLite sidecar could escape the clone lock and mutate a
        // different datadir when SQLite opens it read-write.
        RequireUnlinkedMaintenancePath(blockchain, true);
        RequireUnlinkedMaintenancePath(chain_path, true);
        // Inspect a missing index for a surviving v3 backup before the usual
        // missing-file refusal. Reject linked files and SQLite sidecars first,
        // so the read-only probe never follows a linked source out of the
        // locked root.
        RequireUnlinkedMaintenancePath(index_path, false, true);
        for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
            auto sidecar = index_path;
            sidecar += suffix;
            RequireUnlinkedMaintenancePath(sidecar, false, true);
        }
        const auto version = dinero::ReadWalletIndexSchemaVersionReadOnly(index_path);
        // A published v2 backup is the valid interrupted-upgrade state.
        // The offline upgrader verifies it against the v2 source before
        // committing; normal daemon startup still fences that same backup.
        const bool valid_v2_retry_candidate = version && *version == 2;
        if ((!version || *version != 3) &&
            dinero::WalletIndexHasFullArchiveV3FootprintReadOnly(
                index_path, !valid_v2_retry_candidate))
            throw std::runtime_error("Wallet index v3 footprint remains; refusing legacy offline upgrade or status");
        RequireUnlinkedMaintenancePath(index_path, false);
        if (!dinero::storage::OrchardHandoffControlsAbsent(blockchain))
            throw std::runtime_error("Wallet index v3 upgrade refuses an activation handoff");
        dinero::ChainDB chain;
        const auto opened = chain.initReadOnlyForWalletIndexMaintenance(chain_path);
        if (opened != dinero::Status::Ok)
            throw std::runtime_error(std::string("Wallet index v3 upgrade requires existing full ChainDB: ") +
                                     dinero::StatusToString(opened));
        const auto genesis = chain.getBlockHashByHeight(0);
        if (!genesis.ok() ||
            genesis.value() != dinero::uint256::FromHexUnsafe(dinero::Params().genesis_hash))
            throw std::runtime_error("Wallet index v3 upgrade chain genesis does not match selected network");
        dinero::storage::RequireFullOrchardStorage(chain);
        if (dinero::storage::ReadOrchardSnapshotBase(chain))
            throw std::runtime_error("Wallet index v3 upgrade refuses a snapshot source");
        if (const auto refusal = dinero::PreBaseMarkerRefusal(chain.getPreBaseCoinSetBase(), "upgrade"))
            throw std::runtime_error(*refusal);
        const auto prune_height = chain.getPruneHeight();
        if (!prune_height.ok() || prune_height.value() != 0)
            throw std::runtime_error("Wallet index v3 upgrade requires unpruned block storage");
        if (!version || (*version != 2 && *version != 3))
            throw std::runtime_error("Wallet index v3 upgrade requires an initialized v2 or verifiable v3 index");
        if (dinero::WalletIndexHasImportedSnapshotMarkerReadOnly(index_path))
            throw std::runtime_error("Wallet index v3 upgrade refuses imported wallet snapshot state");
        if (status_only) {
            // SQLite's read-only WAL connection can create an empty -wal and
            // a -shm coordination file. It must not write index pages,
            // checkpoint a durable WAL, or create a rollback backup.
            if (*version == 3) (void)dinero::RequireFullArchiveWalletIndexV3(index_path);
            std::cout << "wallet_index_v3_status="
                      << (*version == 2 ? "upgrade_available" : "ready") << '\n';
            return 0;
        }
        const auto upgraded = dinero::UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
        const auto verified = dinero::RequireFullArchiveWalletIndexV3(index_path);
        if (verified.rollback_backup != upgraded.rollback_backup)
            throw std::runtime_error("Wallet index v3 upgrade backup changed during verification");
        std::cout << "Wallet index v3 offline upgrade verified; rollback backup: "
                  << verified.rollback_backup << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Wallet index v3 offline upgrade refused: " << error.what() << '\n';
        return 1;
    }
}

// A foreground, read-only probe before automatic desktop recovery.
// An empty wallet registry alone is insufficient: orphaned wallet or
// HD-key files still count as wallet material. Unknown state always refuses
// the clean-start offer. The old datadir is never changed by this command.
bool HasLegacyWalletMaterial(const std::filesystem::path& datadir) {
    const auto has_entries = [](const std::filesystem::path& path) {
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        if (error == std::errc::no_such_file_or_directory ||
            (!error && status.type() == std::filesystem::file_type::not_found))
            return false;
        if (error || std::filesystem::is_symlink(status) ||
            !std::filesystem::is_directory(status))
            throw std::runtime_error("Wallet material directory cannot be verified: " + path.string());
        std::filesystem::directory_iterator it(path, error);
        if (error) throw std::runtime_error("Wallet material directory cannot be read: " + path.string());
        return it != std::filesystem::directory_iterator{};
    };
    if (has_entries(datadir / "wallets") || has_entries(datadir / "hd_wallet"))
        return true;
    // Keep the same exclusions as wallet adoption. In particular, an older
    // wallet.conf may be the only remaining copy of a wallet seed.
    for (const auto* name : {"wallet.dat", "wallet.db", "wallet.conf", "mediator_key.dat",
                             "pool/pool_accounting.sqlite"}) {
        std::error_code error;
        const auto status = std::filesystem::symlink_status(datadir / name, error);
        if (error == std::errc::no_such_file_or_directory ||
            (!error && status.type() == std::filesystem::file_type::not_found))
            continue;
        if (error) throw std::runtime_error("Wallet material file cannot be checked");
        return true;
    }
    const auto swaps = datadir / "swaps";
    if (has_entries(swaps)) {
        for (const auto& file : std::filesystem::directory_iterator(swaps)) {
            if (file.path().filename() != "btc_headers.bin") return true;
        }
    }
    const auto registry = datadir / "wallet_registry.db";
    std::error_code error;
    const auto status = std::filesystem::symlink_status(registry, error);
    if (error == std::errc::no_such_file_or_directory ||
        (!error && status.type() == std::filesystem::file_type::not_found)) {
        // A stranded SQLite journal may still hold wallet registry changes.
        // Do not call this installation empty merely because its main file
        // is absent.
        for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
            auto sidecar = registry;
            sidecar += suffix;
            error.clear();
            const auto sidecar_status = std::filesystem::symlink_status(sidecar, error);
            if (error == std::errc::no_such_file_or_directory ||
                (!error && sidecar_status.type() == std::filesystem::file_type::not_found))
                continue;
            if (error) throw std::runtime_error("Wallet registry sidecar cannot be checked");
            return true;
        }
        return false;
    }
    RequireUnlinkedMaintenancePath(registry, false);
    for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
        auto sidecar = registry;
        sidecar += suffix;
        RequireUnlinkedMaintenancePath(sidecar, false, true);
    }
    return dinero::daemon::WalletRegistryHasRows(registry);
}

int RunLegacySnapshotStatus(const dinero::daemon::DatadirGuard& guard, int argc, char* argv[]) {
    try {
        if (!guard.IsHeld()) throw std::runtime_error("Data directory is not locked");
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--legacy-snapshot-status" || arg == "--regtest" || arg == "-regtest" ||
                arg == "--testnet" || arg == "-testnet") continue;
            if (arg == "--datadir" || arg == "-datadir") { ++i; continue; }
            if (arg.starts_with("--datadir=") || arg.starts_with("-datadir=")) continue;
            throw std::runtime_error("Legacy snapshot status refuses unrelated option: " + arg);
        }
        // A remembered separate profile can be current yet empty. The GUI
        // needs both facts under the same directory lock before switching.
        const auto report = [&](const char* kind, bool rebuild_shielded = false) {
            const bool wallets = HasLegacyWalletMaterial(guard.DataDir());
            if (wallets && rebuild_shielded) kind = "shielded_history_rebuild";
            std::cout << "wallet_material=" << (wallets ? "present" : "empty") << '\n'
                      << "legacy_snapshot_status="
                      << (kind ? kind : (wallets ? "legacy_wallets" : "legacy_empty")) << '\n';
            return 0;
        };
        const auto blockchain = guard.DataDir() / "blockchain";
        const auto index_path = blockchain / "utxo";
        std::error_code error;
        if (!std::filesystem::exists(index_path, error) && !error) {
            return report("missing");
        }
        RequireUnlinkedMaintenancePath(blockchain, true);
        RequireUnlinkedMaintenancePath(index_path, false);
        for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
            auto sidecar = index_path;
            sidecar += suffix;
            RequireUnlinkedMaintenancePath(sidecar, false, true);
        }
        const auto version = dinero::ReadWalletIndexSchemaVersionReadOnly(index_path);
        const bool imported = version && *version == 2 &&
            dinero::WalletIndexHasImportedSnapshotMarkerReadOnly(index_path);
        // Some full-history profiles also cannot open. Check the exact
        // READY + unstamped/populated combination refused by LoadShieldedState.
        // The cache alone says nothing about a legacy layout's authority.
        const auto cache = blockchain / "shielded_nullifiers.db";
        RequireUnlinkedMaintenancePath(cache, false, true);
        const bool unstamped = std::filesystem::is_regular_file(cache) &&
            dinero::daemon::HasUnstampedShieldedRows(cache);
        if (!imported && !unstamped) return report("current_or_full");
        const auto chain_path = blockchain / "chaindb";
        RequireUnlinkedMaintenancePath(chain_path, true);
        dinero::ChainDB chain;
        if (chain.initReadOnlyForWalletIndexMaintenance(chain_path) != dinero::Status::Ok)
            throw std::runtime_error("Chain history cannot be checked");
        const auto genesis = chain.getBlockHashByHeight(0);
        if (!genesis.ok() ||
            genesis.value() != dinero::uint256::FromHexUnsafe(dinero::Params().genesis_hash))
            throw std::runtime_error("Chain genesis does not match selected network");
        if (imported && !dinero::storage::ReadOrchardSnapshotBase(chain)) return report(nullptr);
        return report("current_or_full", unstamped && chain.hasSeparatedShieldedState());
    } catch (const std::exception& error) {
        std::cerr << "Legacy snapshot status refused: " << error.what() << '\n';
        return 1;
    }
}

// --adopt-wallets-status / --adopt-wallets: carry the wallets of an older data
// folder (--from) into a full-history folder (--datadir). See
// daemon/wallet_adoption.h. Both folders are locked for the whole command, so
// no node is running on either; apart from that lock the old folder is only
// read. The status form creates nothing, not even the new folder.
// Output is machine-readable (first line is the format version). Exit status
// is 0 when adoption is possible or done, 1 when it is refused.
int RunWalletAdoption(int argc, char* argv[]) {
    bool adopt = false, status = false;
    std::string from, target;
    const auto refuse = [](const std::string& reason, const std::string& detail = {}) {
        dinero::daemon::AdoptionReport report;
        report.reason = reason; report.detail = detail;
        dinero::daemon::PrintAdoptionReport(std::cout, report, false);
        return 1;
    };
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&](const std::string& name, std::string& out) {
            if (arg == name) {
                if (i + 1 >= argc || !argv[i + 1] || !*argv[i + 1]) return false;
                out = argv[++i]; return true;
            }
            if (arg.rfind(name + "=", 0) == 0) { out = arg.substr(name.size() + 1); return !out.empty(); }
            return false;
        };
        if (arg == "--adopt-wallets") { adopt = true; continue; }
        if (arg == "--adopt-wallets-status") { status = true; continue; }
        if (arg == "--from" || arg.rfind("--from=", 0) == 0) {
            if (!from.empty() || !value("--from", from)) return refuse("bad_arguments", "--from");
            continue;
        }
        if (arg == "--datadir" || arg.rfind("--datadir=", 0) == 0) {
            if (!target.empty() || !value("--datadir", target)) return refuse("bad_arguments", "--datadir");
            continue;
        }
        if (arg == "-datadir" || arg.rfind("-datadir=", 0) == 0) {
            if (!target.empty() || !value("-datadir", target)) return refuse("bad_arguments", "-datadir");
            continue;
        }
        return refuse("bad_arguments", arg);
    }
    if (adopt == status || from.empty() || target.empty()) return refuse("bad_arguments");
    // A ".." after a link means two different places: where the path leads on
    // disk (the lock, and any later node start) and where it leads as text
    // (the copy). Neither folder may be named that way.
    const auto has_parent_reference = [](const std::string& text) {
        for (const auto& part : std::filesystem::path(text)) if (part == "..") return true;
        return false;
    };
    if (has_parent_reference(from)) return refuse("bad_arguments", "--from");
    if (has_parent_reference(target)) return refuse("bad_arguments", "--datadir");
    try {
        std::error_code error;
        // Before any lock file is created anywhere: the new folder must not be
        // the old one, inside it, or around it.
        if (const auto conflict = dinero::daemon::AdoptionPathConflict(from, target); !conflict.empty())
            return refuse(conflict);
        // An old-snapshot folder as the destination would rebuild nothing.
        const auto index = std::filesystem::path(target) / "blockchain" / "utxo";
        if (std::filesystem::exists(index, error) && dinero::WalletIndexHasImportedSnapshotMarkerReadOnly(index))
            return refuse("target_is_snapshot");
        dinero::daemon::DatadirGuard source_guard, target_guard;
        std::string lock_error;
        if (std::filesystem::is_directory(from, error) && !source_guard.Acquire(from, lock_error)) {
            // The lock is a file in the old folder. A folder this user cannot
            // write (a read-only disk, a backup) cannot take it, and no node
            // can be running there either: it would need to write. Only a
            // folder that could have been locked and was not is "in use".
#ifdef _WIN32
            const bool writable = ::_waccess(std::filesystem::path(from).c_str(), 2) == 0;
#else
            const bool writable = ::access(from.c_str(), W_OK) == 0;
#endif
            if (writable) return refuse("source_in_use", lock_error);
        }
        if (status) {
            if (std::filesystem::is_directory(target, error) && !target_guard.Acquire(target, lock_error))
                return refuse("target_in_use", lock_error);
            const auto report = dinero::daemon::InspectWalletAdoption(from, target);
            dinero::daemon::PrintAdoptionReport(std::cout, report, false);
            return report.Ok() ? 0 : 1;
        }
        // Decide everything that can be decided before the new folder exists.
        const auto preview = dinero::daemon::InspectWalletAdoption(from, target);
        if (!preview.Ok()) { dinero::daemon::PrintAdoptionReport(std::cout, preview, false); return 1; }
        std::filesystem::create_directories(target, error);
        if (error) return refuse("target_not_writable");
        if (!target_guard.Acquire(target, lock_error)) return refuse("target_in_use", lock_error);
        const auto report = dinero::daemon::AdoptWallets(from, target);
        dinero::daemon::PrintAdoptionReport(std::cout, report, true);
        return report.Ok() ? 0 : 1;
    } catch (const std::exception& error) {
        return refuse("copy_failed", error.what());
    }
}

const char* GetHomeDirEnv() {
    const char* home = std::getenv("HOME");
#ifdef _WIN32
    if (!home || !*home) {
        home = std::getenv("USERPROFILE");
    }
#endif
    return home;
}

void LogShutdownPhase(const char* phase,
                      const ShutdownClock::time_point& start,
                      const std::string& detail = {}) {
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(ShutdownClock::now() - start).count();
    std::cout << "[ShutdownPhase] phase=" << phase
              << " elapsed_ms=" << elapsed_ms;
    if (!detail.empty()) {
        std::cout << " detail=\"" << detail << "\"";
    }
    std::cout << std::endl;
}

std::string ExpandTildePath(const std::string& path) {
    if (path.empty() || path[0] != '~') {
        return path;
    }

    const char* home = GetHomeDirEnv();
    if (!home) {
        return path;
    }

    if (path.size() == 1) {
        return std::string(home);
    }

    if (path[1] == '/') {
        return std::string(home) + path.substr(1);
    }

    return path;
}

std::string ResolveStartupDataDir(int argc, char* argv[], bool use_testnet, bool use_regtest) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--datadir=", 0) == 0) {
            return ExpandTildePath(arg.substr(10));
        }
        if (arg.rfind("-datadir=", 0) == 0) {
            return ExpandTildePath(arg.substr(9));
        }
        if ((arg == "--datadir" || arg == "-datadir") && i + 1 < argc) {
            return ExpandTildePath(argv[i + 1]);
        }
    }

    const char* home = GetHomeDirEnv();
    if (!home) {
        return {};
    }

    if (use_regtest) {
        return std::string(home) + "/.dinero/regtest";
    }
    if (use_testnet) {
        return std::string(home) + "/.dinero/testnet";
    }
    return std::string(home) + "/.dinero";
}

long ParseEmbeddedParentPid(const std::string& value) {
    try {
        size_t consumed = 0;
        long pid = std::stol(value, &consumed);
        if (consumed == value.size() && pid > 1) {
            return pid;
        }
    } catch (...) {
    }
    return 0;
}

// The program that started this one holds the other end of the standard input
// and closes it to ask for a clean stop. That works on every system, also on
// Windows where a program without a window cannot be sent a signal, and also
// while there is no RPC yet. The plain read keeps no stream lock at exit.
void StopWhenStandardInputCloses() {
    std::thread([] {
        char bytes[64];
#ifdef _WIN32
        const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
        if (in == nullptr || in == INVALID_HANDLE_VALUE) return;
        DWORD count = 0;
        while (ReadFile(in, bytes, sizeof(bytes), &count, nullptr) && count > 0) {}
#else
        ssize_t count = 0;
        do count = ::read(STDIN_FILENO, bytes, sizeof(bytes));
        while (count > 0 || (count < 0 && errno == EINTR));
#endif
        std::cout << "[EmbeddedParent] Asked to stop\n" << std::flush;
        g_shutdown_requested.store(true);
    }).detach();
}

#ifndef _WIN32
void RequestShutdownFromParentMonitor(const char* reason) {
    std::cout << "[EmbeddedParent] " << reason << "; initiating shutdown\n";
    g_shutdown_requested.store(true);
}

void StartEmbeddedParentMonitor(pid_t parent_pid) {
    if (parent_pid <= 1) {
        return;
    }

#if defined(__linux__)
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) {
        std::cerr << "[EmbeddedParent] Warning: PR_SET_PDEATHSIG failed: "
                  << std::strerror(errno) << "\n";
    }
    if (getppid() != parent_pid) {
        RequestShutdownFromParentMonitor("parent exited before monitor armed");
        return;
    }
    std::cout << "[EmbeddedParent] Linux parent-death SIGTERM armed for pid "
              << parent_pid << "\n";
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    std::thread([parent_pid]() {
        int kq = kqueue();
        if (kq == -1) {
            std::cerr << "[EmbeddedParent] Warning: kqueue failed: "
                      << std::strerror(errno) << "; falling back to polling\n";
        } else {
            struct kevent event;
            EV_SET(&event, static_cast<uintptr_t>(parent_pid), EVFILT_PROC,
                   EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
            if (kevent(kq, &event, 1, nullptr, 0, nullptr) == 0) {
                struct kevent fired;
                if (kevent(kq, nullptr, 0, &fired, 1, nullptr) > 0) {
                    close(kq);
                    RequestShutdownFromParentMonitor("parent process exited");
                    return;
                }
            } else {
                std::cerr << "[EmbeddedParent] Warning: kevent registration failed: "
                          << std::strerror(errno) << "; falling back to polling\n";
            }
            close(kq);
        }

        while (!g_shutdown_requested.load()) {
            if (kill(parent_pid, 0) != 0 && errno == ESRCH) {
                RequestShutdownFromParentMonitor("parent process disappeared");
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }).detach();
    std::cout << "[EmbeddedParent] kqueue parent monitor armed for pid "
              << parent_pid << "\n";
#else
    std::thread([parent_pid]() {
        while (!g_shutdown_requested.load()) {
            if (kill(parent_pid, 0) != 0 && errno == ESRCH) {
                RequestShutdownFromParentMonitor("parent process disappeared");
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }).detach();
    std::cout << "[EmbeddedParent] polling parent monitor armed for pid "
              << parent_pid << "\n";
#endif
}
#endif

#ifdef _WIN32
constexpr const char* kWindowsServiceName = "Dinerod";

SERVICE_STATUS_HANDLE g_service_status_handle = nullptr;
SERVICE_STATUS g_service_status = {};
std::atomic<int> g_service_exit_code{0};
std::vector<std::string> g_service_arg_storage;
std::vector<char*> g_service_argv;
std::thread g_service_worker;

bool HasWindowsServiceFlag(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--service" || arg == "-service") {
            return true;
        }
    }
    return false;
}

void PrepareWindowsServiceArgs(int argc, char* argv[]) {
    g_service_arg_storage.clear();
    g_service_arg_storage.reserve(static_cast<size_t>(argc));

    for (int i = 0; i < argc; ++i) {
        const std::string arg = argv[i] ? argv[i] : "";
        if (i > 0 && (arg == "--service" || arg == "-service")) {
            continue;
        }
        g_service_arg_storage.push_back(arg);
    }

    g_service_argv.clear();
    g_service_argv.reserve(g_service_arg_storage.size());
    for (auto& arg : g_service_arg_storage) {
        g_service_argv.push_back(arg.data());
    }
}

void ReportWindowsServiceStatus(DWORD state,
                                DWORD win32_exit_code = NO_ERROR,
                                DWORD service_exit_code = 0,
                                DWORD wait_hint_ms = 0) {
    if (!g_service_status_handle) {
        return;
    }

    static DWORD checkpoint = 1;
    g_service_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_service_status.dwCurrentState = state;
    g_service_status.dwControlsAccepted =
        (state == SERVICE_START_PENDING || state == SERVICE_STOPPED)
            ? 0
            : (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN);
    g_service_status.dwWin32ExitCode = win32_exit_code;
    g_service_status.dwServiceSpecificExitCode = service_exit_code;
    g_service_status.dwWaitHint = wait_hint_ms;
    g_service_status.dwCheckPoint =
        (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
            ? checkpoint++
            : 0;

    SetServiceStatus(g_service_status_handle, &g_service_status);
}

DWORD WINAPI DinerodServiceControlHandler(DWORD control,
                                          DWORD,
                                          LPVOID,
                                          LPVOID) {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportWindowsServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 0, 30000);
        g_shutdown_requested.store(true);
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        ReportWindowsServiceStatus(g_service_status.dwCurrentState);
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI DinerodServiceMain(DWORD, LPSTR*) {
    g_service_status_handle =
        RegisterServiceCtrlHandlerExA(kWindowsServiceName,
                                      DinerodServiceControlHandler,
                                      nullptr);
    if (!g_service_status_handle) {
        return;
    }

    ReportWindowsServiceStatus(SERVICE_START_PENDING, NO_ERROR, 0, 30000);
    g_shutdown_requested.store(false);
    g_service_exit_code.store(0);

    g_service_worker = std::thread([]() {
        const int rc = RunDaemonMain(static_cast<int>(g_service_argv.size()),
                                     g_service_argv.data(),
                                     true);
        g_service_exit_code.store(rc);
    });

    ReportWindowsServiceStatus(SERVICE_RUNNING);
    g_service_worker.join();

    const int rc = g_service_exit_code.load();
    ReportWindowsServiceStatus(SERVICE_STOPPED,
                               rc == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR,
                               static_cast<DWORD>(rc),
                               0);
}

int RunWindowsService(int argc, char* argv[]) {
    PrepareWindowsServiceArgs(argc, argv);

    SERVICE_TABLE_ENTRYA service_table[] = {
        {const_cast<LPSTR>(kWindowsServiceName), DinerodServiceMain},
        {nullptr, nullptr},
    };

    if (!StartServiceCtrlDispatcherA(service_table)) {
        const DWORD err = GetLastError();
        std::cerr << "[WindowsService] StartServiceCtrlDispatcher failed: "
                  << err << ". Run without --service for console mode.\n";
        return 1;
    }
    return g_service_exit_code.load();
}

BOOL WINAPI ConsoleControlHandler(DWORD control_type) {
    switch (control_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_shutdown_requested.store(true);
        return TRUE;
    default:
        return FALSE;
    }
}
#endif

}  // namespace

// Signal handler for clean shutdown
void signal_handler(int signal) {
    std::cout << "\n[Signal] Received signal " << signal << ", initiating shutdown...\n";
    g_shutdown_requested = true;
}

// Asked to stop before the start was through: not a failure.
static bool StoppedWhileStarting() {
    if (!g_shutdown_requested) return false;
    std::cout << "[Shutdown] Stopped while starting\n" << std::flush;
    return true;
}

// Print usage information
void print_usage(const char* program_name) {
    std::cout << "Usage: " << program_name << " [options]\n\n";
    std::cout << "Options:\n";
    std::cout << "  --help              Show this help message\n";
    std::cout << "  --version           Show version information\n";
    std::cout << "  --consensus-sixty-second-height=<height>  REGTEST-only timing/tail activation\n";
    std::cout << "  --datadir=<dir>     Specify data directory\n";
    std::cout << "  --rpcport=<port>           RPC server port (default: 20998)\n";
    std::cout << "  --p2pport=<port>           P2P network port (default: 20999)\n";
    std::cout << "  --portmap=<0|auto|upnp|natpmp> Try router port mapping for inbound P2P\n";
    std::cout << "  --upnp=1 / --natpmp=1     Compatibility aliases for --portmap\n";
    std::cout << "  --onion=<auto|host[:port]> SOCKS5 proxy for .onion P2P peers (auto checks 9050/9150)\n";
    std::cout << "  --listenonion=1            Create and advertise a persistent Tor v3 onion service\n";
    std::cout << "  --torcontrol=<host:port>   Tor control endpoint for --listenonion (default 127.0.0.1:9051)\n";
    std::cout << "  --torcontrolpassword=<pw>  Tor control password fallback when COOKIE auth is unavailable\n";
    std::cout << "  --externalip=<host[:port]> Advertise a reachable clearnet or onion endpoint\n";
    std::cout << "  --p2p.name=<name>          Public peer nickname, up to 24 characters (default: off)\n";
    std::cout << "  --wallet-socket-port=<port> Wallet socket server port (default: 50051)\n";
    std::cout << "  --regtest                  Use regression test network\n";
#ifdef DINERO_SHIELDED_REGTEST_FORK
    std::cout << "  --dinero-light-regtest     Commit the Orchard catalog for private mobile regtest peers\n";
    std::cout << "  --regtest-without-orchard  Keep Orchard dormant, for legacy shielded pool tests\n";
    std::cout << "  --regtest-old-shielded-rules  Act as a node that never upgraded past the old Orchard rules\n";
#endif
    std::cout << "  --regtest-enforce-pow      Enforce PoW/ASERT in an isolated fresh regtest datadir\n";
    std::cout << "  --testnet           Use test network\n";
    std::cout << "  -daemon             Run in background (Unix only)\n";
#ifdef _WIN32
    std::cout << "  --service           Run under Windows Service Control Manager\n";
#endif
    std::cout << "  --embedded-parent-pid=<pid>  Internal: shut down when GUI parent exits\n";
    std::cout << "  --stop-when-stdin-closes=1   Internal: shut down when the program that started this one closes the pipe\n";
    std::cout << "\n";
    std::cout << "Recovery Options:\n";
    std::cout << "  --reindex                      Rebuild block index and UTXO set from blk*.dat files\n";
    std::cout << "  --reindex-chainstate           Rebuild UTXO set only (faster, keeps block index)\n";
    std::cout << "  --repair-db                    Scan databases for issues (read-only report)\n";
    std::cout << "  --repair-db --confirm          Scan AND repair detected issues\n";
    std::cout << "  --upgrade-wallet-index-v3 --datadir=<dir>  Offline full-archive v2 index upgrade; exits after verification\n";
    std::cout << "  --wallet-index-v3-status --datadir=<dir>  Read-only full-archive wallet index preflight\n";
    std::cout << "  --legacy-snapshot-status --datadir=<dir>  Read-only old-snapshot and wallet-material preflight\n";
    std::cout << "  --adopt-wallets-status --from=<old dir> --datadir=<new dir>  Read-only check before copying wallets\n";
    std::cout << "  --adopt-wallets --from=<old dir> --datadir=<new dir>  Copy wallets into a full-history folder; old folder is only read\n";
    std::cout << "  --wipe-stale-chain             Wipe incompatible chain data (backs up wallet first)\n";
    std::cout << "\n";
    std::cout << "Diagnostics:\n";
    std::cout << "  doctor                         Run node health checks (read-only)\n";
    std::cout << "  doctor --deep                  Run extended health checks\n";
    std::cout << "  doctor --help                  Show doctor usage\n";
    std::cout << "\n";
    std::cout << "Storage & Pruning:\n";
    std::cout << "  -prune=<N>                     Prune old blocks, keep N recent (min 288)\n";
    std::cout << "  -prune=0                       Headers-only mode (no block data)\n";
    std::cout << "  -archival                      Full archival node (keep all blocks, default)\n";
    std::cout << "  --p2p.offline=1                Disable peer bootstrap/listeners for zero-peer local replay\n";
    std::cout << "\n";
    std::cout << "Stratum Mining:\n";
    std::cout << "  Stratum is a separate binary: dinero-stratum\n";
    std::cout << "  Example: dinero-stratum --rpcport=20998 --stratumport=3333\n";
    std::cout << "\n";
    std::cout << "Pool Accounting (disabled by default):\n";
    std::cout << "  --pool.accounting.enable=1  Enable pool.* accounting RPC + pool DB\n";
    std::cout << "\n";
}

int RunDaemonMain(int argc, char* argv[], bool running_as_windows_service) {
    // Package inspection exits before arguments, datadirs, services or sockets.
    // The verifier also passes --version so an older binary exits safely.
    if ((argc == 2 || (argc == 3 && std::string(argv[2]) == "--version")) &&
        std::string(argv[1]) == "--orchard-build-info") {
#if defined(DINERO_HAS_ORCHARD_BUILD_INFO) && DINERO_HAS_ORCHARD_BUILD_INFO
        DineroOrchardProtocol profile{};
        if (dinero_orchard_protocol_v1(&profile) != DINERO_ORCHARD_OK) return 1;
        std::cout << "{\"schema\":1,\"component\":\"dinerod\",\"orchard_backend\":true,\"profile\":["
                  << profile.transaction_version << ',' << profile.bundle_wire_profile << ','
                  << profile.pool_profile << ',' << profile.circuit_profile << ','
                  << profile.effect_commitment_version << "]}\n";
#else
        std::cout << "{\"schema\":1,\"component\":\"dinerod\",\"orchard_backend\":false,\"profile\":null}\n";
#endif
        return 0;
    }
    // Handle "doctor" subcommand immediately (before general arg parsing)
    // This ensures doctor gets its own --help, --deep, etc. without interference
    if (argc >= 2 && std::string(argv[1]) == "doctor") {
        return dinero::doctor::RunDoctorCommand(argc, argv);
    }
    // Offline wallet adoption takes two data folders and its own strict
    // argument list, so it is handled before general argument parsing.
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--adopt-wallets" || arg == "--adopt-wallets-status") return RunWalletAdoption(argc, argv);
    }

    // Banner is printed AFTER daemonization (if -daemon flag used)
    // to avoid duplicate output from fork()

    // Parse command line arguments
    bool show_help = false;
    bool show_version = false;
    bool use_testnet = false;
    bool use_regtest = false;
    bool regtest_enforce_pow = false;
    bool private_light_regtest = false;
    bool regtest_without_orchard = false;
    bool regtest_old_shielded_rules = false;
    bool explicit_datadir = false;
    bool run_as_daemon = false;
    bool do_reindex = false;
    bool do_reindex_chainstate = false;
    bool do_repair_db = false;
    bool upgrade_wallet_index_v3 = false;
    bool wallet_index_v3_status = false;
    bool legacy_snapshot_status = false;
    bool repair_confirm = false;
    bool wipe_stale_chain = false;
    long embedded_parent_pid = 0;
    bool stop_when_stdin_closes = false;
    uint16_t wallet_socket_port = 0;  // 0 = use default (will be set from env or default)
    long shielded_epoch_reset_override = -1;  // <0 = unset; REGTEST test-only fork activation
    long shielded_spend_auth_override = -1;
    int64_t compact_regtest_override = -1;
    int64_t private_covenant_override = -1;   // paired auth activation/reset; REGTEST only
    int64_t contextual_locks_height_override = -1;
    int64_t sixty_second_height_override = -1;
    int64_t joint_release_height_override = -1;
    // long long: `long` is 32-bit on LLP64 Windows, where the documented
    // UINT32_MAX (= dormant) value must still parse exactly as on LP64.
    long long state_commitment_height_override = -1;   // <0 = unset; REGTEST only (UINT32_MAX = dormant)
    long long state_commitment_burial_override = -1;   // <0 = unset; REGTEST only

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg.rfind("--datadir=", 0) == 0 || arg.rfind("-datadir=", 0) == 0 ||
            arg == "--datadir" || arg == "-datadir") explicit_datadir = true;
        if (arg == "--dinero-light-regtest") {
#ifdef DINERO_SHIELDED_REGTEST_FORK
            private_light_regtest = true;
#else
            std::cerr << "Dinero light regtest profile is not compiled\n"; return 1;
#endif
        } else if (arg == "--regtest-without-orchard") {
#ifdef DINERO_SHIELDED_REGTEST_FORK
            regtest_without_orchard = true;
#else
            std::cerr << "Orchard is already dormant on this build's regtest\n"; return 1;
#endif
        } else if (arg == "--regtest-old-shielded-rules") {
#ifdef DINERO_SHIELDED_REGTEST_FORK
            regtest_old_shielded_rules = true;
#else
            std::cerr << "This build has no Dinero shielded pool to keep off\n"; return 1;
#endif
        } else if (arg == "--regtest-enforce-pow") {
            regtest_enforce_pow = true;
        } else if (arg.rfind("--regtest-enforce-pow=", 0) == 0) {
            std::cerr << "Use --regtest-enforce-pow without a value\n"; return 1;
        } else if (arg == "--help" || arg == "-h") {
            show_help = true;
        } else if (arg == "--version" || arg == "-v") {
            show_version = true;
        } else if (arg == "--testnet" || arg == "-testnet") {
            use_testnet = true;
        } else if (arg == "--regtest" || arg == "-regtest") {
            use_regtest = true;
        } else if (arg == "-daemon" || arg == "--daemon") {
            run_as_daemon = true;
#ifdef _WIN32
        } else if (arg == "--service" || arg == "-service") {
            // Consumed by main() before entering the daemon lifecycle.
#endif
        } else if (arg.find("--consensus-shielded-epoch-reset-height=") == 0) {
            // REGTEST test-only: activate the shielded epoch reset (and, per the
            // chainparams invariant, cv-binding) at a low height so the
            // boundary/reorg regtest can drive the hard-fork cutover. Refused on
            // any non-regtest chain below.
            const std::string val =
                arg.substr(std::string("--consensus-shielded-epoch-reset-height=").size());
            try {
                shielded_epoch_reset_override = std::stol(val);
            } catch (const std::exception&) {
                std::cerr << "Error: invalid --consensus-shielded-epoch-reset-height value: "
                          << val << "\n";
                return 1;
            }
        } else if (arg.find("--consensus-release-height=") == 0) {
#ifndef DINERO_ENABLE_COMPACT_REGTEST
            std::cerr << "Joint release override is not compiled into this build\n";
            return 1;
#else
            const auto value = arg.substr(std::string("--consensus-release-height=").size());
            try {
                size_t parsed = 0;
                const auto height = std::stoull(value, &parsed);
                if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
                    parsed != value.size() || height == 0 || height >= UINT32_MAX)
                    throw std::invalid_argument("height");
                joint_release_height_override = static_cast<int64_t>(height);
            } catch (...) { std::cerr << "Invalid joint release activation height\n"; return 1; }
#endif
        } else if (arg.find("--consensus-sixty-second-height=") == 0) {
            const auto value = arg.substr(std::string("--consensus-sixty-second-height=").size());
            try {
                size_t parsed = 0;
                const auto height = std::stoull(value, &parsed);
                if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
                    parsed != value.size() || height == 0 || height > UINT32_MAX)
                    throw std::invalid_argument("height");
                sixty_second_height_override = static_cast<int64_t>(height);
            } catch (...) { std::cerr << "Invalid sixty-second activation height\n"; return 1; }
        } else if (arg.find("--consensus-contextual-locks-height=") == 0) {
            const auto value = arg.substr(std::string("--consensus-contextual-locks-height=").size());
            try {
                size_t parsed = 0;
                const auto height = std::stoull(value, &parsed);
                if (parsed != value.size() || height > UINT32_MAX || value.empty() || value[0] == '-') throw std::invalid_argument("height");
                contextual_locks_height_override = static_cast<int64_t>(height);
            } catch (...) { std::cerr << "Invalid contextual locks height\n"; return 1; }
        } else if (arg.find("--consensus-state-commitment-height=") == 0) {
            // REGTEST test-only: move (or, with 4294967295, disarm) the
            // state_commitment_v1 activation so pre-existing e2e suites whose
            // subject is NOT commitment enforcement can run dormant, while the
            // enforcement suites use regtest's active-at-1 default. Refused on
            // any non-regtest chain below — mainnet/testnet activation is set
            // exclusively in chainparams via the governance process.
            const std::string val =
                arg.substr(std::string("--consensus-state-commitment-height=").size());
            try {
                state_commitment_height_override = std::stoll(val);
            } catch (const std::exception&) {
                std::cerr << "Error: invalid --consensus-state-commitment-height value: "
                          << val << "\n";
                return 1;
            }
        } else if (arg.find("--consensus-state-commitment-burial-depth=") == 0) {
            const std::string val = arg.substr(
                std::string("--consensus-state-commitment-burial-depth=").size());
            try {
                state_commitment_burial_override = std::stoll(val);
            } catch (const std::exception&) {
                std::cerr << "Error: invalid --consensus-state-commitment-burial-depth value: "
                          << val << "\n";
                return 1;
            }
        } else if (arg.find("--consensus-private-covenant-height=") == 0) {
            try {
                const auto value = arg.substr(std::string("--consensus-private-covenant-height=").size());
                size_t used = 0; private_covenant_override = std::stoll(value,&used);
                if (used != value.size() || private_covenant_override < 0 || private_covenant_override >= UINT32_MAX)
                    throw std::invalid_argument("height out of range");
            } catch (const std::exception&) { std::cerr << "Invalid private covenant height\n"; return 1; }
        } else if (arg.find("--consensus-shielded-compact-height=") == 0) {
#ifndef DINERO_ENABLE_COMPACT_REGTEST
            std::cerr << "Compact regtest activation override is not compiled into this build\n";
            return 1;
#else
            try {
                const auto value = arg.substr(std::string("--consensus-shielded-compact-height=").size());
                size_t used = 0;
                compact_regtest_override = std::stoll(value, &used);
                if (used != value.size() || compact_regtest_override < 0 || compact_regtest_override >= UINT32_MAX)
                    throw std::invalid_argument("height out of range");
            } catch (const std::exception&) {
                std::cerr << "Invalid compact regtest height\n"; return 1;
            }
#endif
        } else if (arg.find("--consensus-shielded-spend-auth-height=") == 0) {
            const std::string val = arg.substr(
                std::string("--consensus-shielded-spend-auth-height=").size());
            try {
                shielded_spend_auth_override = std::stol(val);
            } catch (const std::exception&) {
                std::cerr << "Error: invalid --consensus-shielded-spend-auth-height value: "
                          << val << "\n";
                return 1;
            }
        } else if (arg == "--reindex") {
            do_reindex = true;
        } else if (arg == "--reindex-chainstate") {
            do_reindex_chainstate = true;
        } else if (arg == "--repair-db") {
            do_repair_db = true;
        } else if (arg == "--upgrade-wallet-index-v3") {
            upgrade_wallet_index_v3 = true;
        } else if (arg == "--wallet-index-v3-status") {
            wallet_index_v3_status = true;
        } else if (arg == "--legacy-snapshot-status") {
            legacy_snapshot_status = true;
        } else if (arg.starts_with("--upgrade-wallet-index-v3=")) {
            std::cerr << "Use --upgrade-wallet-index-v3 without a value\n"; return 1;
        } else if (arg.starts_with("--wallet-index-v3-status=")) {
            std::cerr << "Use --wallet-index-v3-status without a value\n"; return 1;
        } else if (arg.starts_with("--legacy-snapshot-status=")) {
            std::cerr << "Use --legacy-snapshot-status without a value\n"; return 1;
        } else if (arg == "--confirm") {
            repair_confirm = true;
        } else if (arg == "--wipe-stale-chain" || arg == "--auto-wipe-stale-chain") {
            wipe_stale_chain = true;
        } else if (arg.find("--embedded-parent-pid=") == 0) {
            embedded_parent_pid = ParseEmbeddedParentPid(arg.substr(22));
        } else if (arg == "--stop-when-stdin-closes=1") {
            stop_when_stdin_closes = true;
        } else if (arg.find("--wallet-socket-port=") == 0) {
            std::string port_str = arg.substr(21);  // Skip "--wallet-socket-port="
            try {
                int port_val = std::stoi(port_str);
                if (port_val > 0 && port_val <= 65535) {
                    wallet_socket_port = static_cast<uint16_t>(port_val);
                } else {
                    std::cerr << "Error: Invalid port number: " << port_str << " (must be 1-65535)\n";
                    return 1;
                }
            } catch (const std::exception& e) {
                std::cerr << "Error: Invalid port number: " << port_str << "\n";
                return 1;
            }
        }
    }

    // Check environment variable if CLI flag wasn't provided
    if (wallet_socket_port == 0) {
        const char* env_port = std::getenv("DINERO_WALLET_SOCKET_PORT");
        if (env_port != nullptr) {
            try {
                int port_val = std::stoi(env_port);
                if (port_val > 0 && port_val <= 65535) {
                    wallet_socket_port = static_cast<uint16_t>(port_val);
                    std::cout << "Using wallet socket port from DINERO_WALLET_SOCKET_PORT: " << wallet_socket_port << "\n";
                } else {
                    std::cerr << "Error: Invalid DINERO_WALLET_SOCKET_PORT value: " << env_port << " (must be 1-65535)\n";
                    return 1;
                }
            } catch (const std::exception& e) {
                std::cerr << "Error: Invalid DINERO_WALLET_SOCKET_PORT value: " << env_port << "\n";
                return 1;
            }
        }
    }

    // Use default port if neither CLI nor env var specified
    if (wallet_socket_port == 0) {
        wallet_socket_port = 50051;  // Default
    }

    if (int(upgrade_wallet_index_v3) + int(wallet_index_v3_status) +
            int(legacy_snapshot_status) > 1) {
        std::cerr << "Choose one wallet history maintenance command\n";
        return 1;
    }
    if ((upgrade_wallet_index_v3 || wallet_index_v3_status || legacy_snapshot_status) &&
        (!explicit_datadir || run_as_daemon || running_as_windows_service ||
         do_reindex || do_reindex_chainstate || do_repair_db || repair_confirm ||
         wipe_stale_chain || embedded_parent_pid > 0 || show_help || show_version ||
         (use_regtest && use_testnet))) {
        std::cerr << "Wallet index v3 upgrade requires an explicit datadir and foreground-only maintenance\n";
        return 1;
    }
    if (upgrade_wallet_index_v3 || wallet_index_v3_status || legacy_snapshot_status) {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if ((arg == "--datadir" || arg == "-datadir" ||
                 arg == "--conf" || arg == "-conf") &&
                (i + 1 >= argc || !argv[i + 1] || !*argv[i + 1] || argv[i + 1][0] == '-')) {
                std::cerr << "Wallet index v3 upgrade option needs a path\n";
                return 1;
            }
            if ((arg.starts_with("--datadir=") || arg.starts_with("-datadir=")) &&
                arg.find('=') == arg.size() - 1) {
                std::cerr << "Wallet index v3 upgrade needs an explicit datadir\n";
                return 1;
            }
        }
    }

    if (show_help) {
        print_usage(argv[0]);
        return 0;
    }

    if (show_version) {
        std::cout << dinero::build::FormatIdentityMultiline();
        return 0;
    }

    if (embedded_parent_pid > 0 && run_as_daemon) {
        std::cerr << "[EmbeddedParent] --embedded-parent-pid conflicts with --daemon; "
                  << "running in foreground child mode so parent-death cleanup works.\n";
        run_as_daemon = false;
    }

    // Handle --repair-db before daemon startup
    if (do_repair_db) {
        // Determine datadir from command line or default
        std::string repair_datadir;
        for (int i = 1; i < argc; i++) {
            std::string arg = argv[i];
            if (arg.find("--datadir=") == 0) {
                repair_datadir = arg.substr(10);
                break;
            }
            if (arg.find("-datadir=") == 0) {
                repair_datadir = arg.substr(9);
                break;
            }
            if ((arg == "--datadir" || arg == "-datadir") && i + 1 < argc) {
                repair_datadir = argv[i + 1];
                break;
            }
        }

        // Use default datadir if not specified
        if (repair_datadir.empty()) {
            const char* home = GetHomeDirEnv();
            if (home) {
                if (use_regtest) {
                    repair_datadir = std::string(home) + "/.dinero/regtest";
                } else if (use_testnet) {
                    repair_datadir = std::string(home) + "/.dinero/testnet";
                } else {
                    repair_datadir = std::string(home) + "/.dinero";
                }
            } else {
                std::cerr << "Error: Cannot determine data directory. Use --datadir=<path>\n";
                return 1;
            }
        }

        // Repair scans open ChainDB and --confirm may rewrite it. Hold the
        // same root lock as normal startup and refuse the v3 wallet source
        // before the repair utility can open either database.
        if (std::filesystem::exists(repair_datadir)) {
            dinero::daemon::DatadirGuard repair_guard;
            std::string guard_error;
            if (!repair_guard.Acquire(repair_datadir, guard_error)) {
                std::cerr << "[FATAL] " << guard_error << "\n";
                return 1;
            }
            try {
                const auto index_path = repair_guard.DataDir() / "blockchain" / "utxo";
                const auto version = dinero::ReadWalletIndexSchemaVersionReadOnly(index_path);
                if ((version && *version == 3) ||
                    dinero::WalletIndexHasFullArchiveV3FootprintReadOnly(index_path)) {
                    std::cerr << "Wallet index v3 repair refused: source or footprint remains; use the verified offline rollback or a separate full-archive recovery procedure\n";
                    return 1;
                }
            } catch (const std::exception& error) {
                std::cerr << "Wallet index repair source probe refused: " << error.what() << '\n';
                return 1;
            }
            return dinero::repair::run_repair_db(repair_guard.DataDir().string(), repair_confirm);
        }
        return dinero::repair::run_repair_db(repair_datadir, repair_confirm);
    }

    // Daemonize if requested (Unix only)
#ifndef _WIN32
    if (run_as_daemon) {
        // Flush output before forking to prevent buffer duplication
        std::cout.flush();
        std::cerr.flush();
        fflush(stdout);
        fflush(stderr);

        // Fork to background
        pid_t pid = fork();
        if (pid < 0) {
            std::cerr << "[FATAL] Failed to fork daemon process\n";
            return 1;
        }
        if (pid > 0) {
            // Parent process: exit immediately without unwinding C++ static
            // objects. Returning from main() after fork can run destructors for
            // thread-owning globals in a process that no longer has the original
            // thread state, which is exactly how we ended up with
            // std::thread::join ESRCH on daemon restart.
            _exit(0);
        }

        // Child process: become session leader
        if (setsid() < 0) {
            std::cerr << "[FATAL] Failed to create new session\n";
            return 1;
        }

        // Fork again to prevent acquiring a controlling terminal
        pid = fork();
        if (pid < 0) {
            std::cerr << "[FATAL] Failed to fork daemon process (second fork)\n";
            return 1;
        }
        if (pid > 0) {
            // First child: same rule as the original parent above. Do not run
            // normal process teardown in the intermediate daemonization
            // process.
            _exit(0);
        }

        // Second child (actual daemon): redirect stdin/stdout/stderr
        freopen("/dev/null", "r", stdin);
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);
    }
#endif

#ifndef _WIN32
    if (embedded_parent_pid > 0) {
        StartEmbeddedParentMonitor(static_cast<pid_t>(embedded_parent_pid));
    }
#endif
    if (stop_when_stdin_closes && !run_as_daemon) StopWhenStandardInputCloses();

    if (private_light_regtest && !regtest_enforce_pow) {
        std::cerr << "--dinero-light-regtest requires --regtest-enforce-pow\n"; return 1;
    }
    if (regtest_enforce_pow && (!use_regtest || use_testnet)) {
        std::cerr << "--regtest-enforce-pow is REGTEST-only\n"; return 1;
    }
    if (regtest_enforce_pow && !explicit_datadir) {
        std::cerr << "PoW profile requires an explicit fresh datadir\n"; return 1;
    }
    std::string startup_datadir = ResolveStartupDataDir(argc, argv, use_testnet, use_regtest);

    dinero::daemon::DatadirGuard datadir_guard;
    if (!startup_datadir.empty()) {
        std::string datadir_guard_error;
        if (!datadir_guard.Acquire(startup_datadir, datadir_guard_error)) {
            std::cerr << "[FATAL] " << datadir_guard_error << "\n";
            return 1;
        }
        startup_datadir = datadir_guard.DataDir().string();
    }

    // A recovery target rebuilds wallet history from the first block. A copy
    // that did not finish must be completed first, and a snapshot must never
    // be loaded there: it would recreate the very folder being recovered from.
    if (!startup_datadir.empty()) {
        const auto recovery = dinero::daemon::RecoveryTargetState(startup_datadir);
        if (recovery == "unfinished") {
            std::cerr << "[FATAL] This data folder holds an unfinished wallet copy. "
                         "Run --adopt-wallets again before starting a node here.\n";
            return 1;
        }
        // A reindex start skips the conversion below, and would leave this
        // folder running on the v2 index that refuses every copied wallet.
        if (!recovery.empty() && (do_reindex || do_reindex_chainstate)) {
            std::cerr << "[FATAL] This data folder is rebuilding wallet history; "
                         "it cannot be started with a reindex option.\n";
            return 1;
        }
        if (!recovery.empty()) {
            for (int i = 1; i < argc; ++i) {
                const std::string arg = argv[i];
                // Options only: a value such as a folder path may contain the
                // word without being a snapshot setting.
                if (arg.empty() || arg[0] != '-') continue;
                const auto name = arg.substr(0, arg.find('='));
                if (name.find("assumeutxo") != std::string::npos) {
                    std::cerr << "[FATAL] This data folder is rebuilding wallet history from the first block; "
                                 "it cannot start from a snapshot (" << name << ").\n";
                    return 1;
                }
            }
        }
    }

    try {
        if (regtest_enforce_pow && startup_datadir.empty())
            throw std::runtime_error("PoW profile requires a fresh datadir");
        if (!startup_datadir.empty())
            dinero::daemon::CheckRegtestPowDatadir(startup_datadir, regtest_enforce_pow);
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n"; return 1;
    }

    // This maintenance command must not run the ordinary genesis guard:
    // checkGenesisGuard opens ChainDB read-write and can normalize a legacy
    // store. The command's own read-only check binds the selected genesis.
    if (upgrade_wallet_index_v3 || wallet_index_v3_status) {
        dinero::SelectParams(use_regtest ? dinero::Chain::REGTEST :
                             use_testnet ? dinero::Chain::TESTNET : dinero::Chain::MAINNET);
        return RunOfflineWalletIndexV3Upgrade(datadir_guard, argc, argv, wallet_index_v3_status);
    }
    if (legacy_snapshot_status) {
        dinero::SelectParams(use_regtest ? dinero::Chain::REGTEST :
                             use_testnet ? dinero::Chain::TESTNET : dinero::Chain::MAINNET);
        return RunLegacySnapshotStatus(datadir_guard, argc, argv);
    }

    bool full_archive_wallet_index_v3 = false;
    try {
        if (!startup_datadir.empty()) {
            const auto index_path = std::filesystem::path(startup_datadir) / "blockchain" / "utxo";
            const auto version = dinero::ReadWalletIndexSchemaVersionReadOnly(index_path);
            full_archive_wallet_index_v3 = version && *version == 3;
            // A wallet recovery folder converts its own index on start. If
            // that conversion was cut short (a kill or power loss after its
            // rollback copy was written and before the index was committed),
            // the index is still v2 with a rollback copy beside it. That is
            // the state the conversion below resumes from, exactly as the
            // offline upgrade command does; refusing it here would leave the
            // folder unable to start again.
            const bool resumable_recovery_conversion = version && *version == 2 &&
                dinero::daemon::RecoveryTargetState(startup_datadir) == "complete";
            if (!full_archive_wallet_index_v3 &&
                dinero::WalletIndexHasFullArchiveV3FootprintReadOnly(index_path, !resumable_recovery_conversion))
                throw std::runtime_error("Wallet index v3 footprint remains; refusing legacy startup and chain wipe");
        }
    } catch (const std::exception& error) {
        std::cerr << "Wallet index startup source probe refused: " << error.what() << '\n';
        return 1;
    }
    if (full_archive_wallet_index_v3 && wipe_stale_chain) {
        std::cerr << "Wallet index v3 startup refuses --wipe-stale-chain; preserve the full-archive wallet source\n";
        return 1;
    }

    // ══════════════════════════════════════════════════════════════════════
    // Genesis Guard: detect stale/incompatible chain data before full init
    //
    // Run this AFTER daemonization. Opening and closing RocksDB before the
    // double-fork path caused restart-only crashes on macOS in daemon mode.
    // Non-daemon launches still preserve the original exit-code behavior.
    // ══════════════════════════════════════════════════════════════════════
    if (!full_archive_wallet_index_v3) {
        if (!startup_datadir.empty()) {
            auto guard_result = dinero::checkGenesisGuard(startup_datadir);

            if (guard_result == dinero::GenesisGuardResult::MISMATCH) {
                if (wipe_stale_chain) {
                    std::cout << "[GenesisGuard] Wiping stale chain data...\n";
                    if (!dinero::wipeStaleChainData(startup_datadir)) {
                        std::cerr << "[GenesisGuard] Failed to wipe stale chain data.\n";
                        return 1;
                    }
                    std::cout << "[GenesisGuard] Chain data wiped. Proceeding with fresh sync.\n";
                } else {
                    // Exit with code 10 so dinero-qt can detect and offer wipe
                    // in foreground launches. In daemon mode the parent has
                    // already exited; the final daemon child still exits early
                    // here rather than starting on incompatible state.
                    return 10;
                }
            } else if (guard_result == dinero::GenesisGuardResult::READ_ERROR) {
                std::cerr << "[GenesisGuard] Warning: could not read chain database. Proceeding anyway.\n";
            }
            // OK and NO_DB: proceed normally
        }
    } else {
        // checkGenesisGuard opens ChainDB read-write and may normalize a
        // legacy layout. DaemonApp validates v3's genesis read-only under the
        // held lock before any chain or wallet service starts.
        std::cout << "[GenesisGuard] Wallet index v3: deferred to read-only full-archive source preflight\n";
    }

    // Print version banner (after daemonization, so only final process prints)
    // Note: In daemon mode, stdout is now /dev/null, but we print anyway for consistency
    if (!run_as_daemon && !running_as_windows_service) {
        auto build_identity = dinero::build::CurrentIdentity();
        std::cout << build_identity.component << " " << build_identity.version << "\n";
        std::cout << "Built: " << build_identity.build_time << "\n";
        std::cout << "\n";
        std::cout << dinero::consensus::kGenesisMotto << "\n";
        std::cout << "\n";
    }

    // Install signal handlers
#ifndef _WIN32
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);  // Ignore broken pipe
    // issue #224: SIGHUP reopens the log file so external logrotate works
    // without leaking the renamed-file handle until restart. The handler only
    // sets an atomic flag (async-signal-safe); the reopen happens on next write.
    signal(SIGHUP, [](int) { dinero::requestLogReopen(); });
#else
    if (!running_as_windows_service) {
        SetConsoleCtrlHandler(ConsoleControlHandler, TRUE);
    }
#endif

    // Select network parameters BEFORE initializing services
    dinero::Chain chain = dinero::Chain::MAINNET;  // Default to mainnet
    if (use_regtest) {
        chain = dinero::Chain::REGTEST;
        std::cout << "[Network] Using regtest network\n";
    } else if (use_testnet) {
        chain = dinero::Chain::TESTNET;
        std::cout << "[Network] Using testnet network\n";
    } else {
        std::cout << "[Network] Using mainnet network\n";
    }

    dinero::SelectParams(chain);
    std::cout << "[Network] Chain parameters initialized: " << dinero::ChainToString(chain) << "\n";

    // REGTEST test-only: this build retires the legacy shielded pool at h102,
    // two blocks after the first coinbase matures. Suites for that pool need a
    // chain where it stays open.
    if (regtest_without_orchard) {
        if (chain != dinero::Chain::REGTEST || private_light_regtest) {
            std::cerr << "[FATAL] --regtest-without-orchard is REGTEST-only and excludes --dinero-light-regtest\n";
            return 1;
        }
        auto& mp = dinero::MutableParams();
        mp.orchard_activation_height = UINT32_MAX;
        mp.orchard_branch_id = 0;
        std::cout << "[Network] REGTEST: Orchard kept dormant (test-only)\n";
    }

    // REGTEST test-only: stands in for a node or miner that did not upgrade,
    // so a test can put both sides of the fork on one peer network.
    if (regtest_old_shielded_rules) {
        if (chain != dinero::Chain::REGTEST) {
            std::cerr << "[FATAL] --regtest-old-shielded-rules is REGTEST-only\n";
            return 1;
        }
#ifdef DINERO_SHIELDED_REGTEST_FORK
        dinero::consensus::g_old_format_fixtures_only = true;
#endif
        std::cout << "[Network] REGTEST: Dinero shielded pool kept off (test-only)\n";
    }

    // REGTEST test-only override: force the shielded epoch reset + cv-binding
    // activation to a low height so the boundary/reorg regtest can exercise the
    // hard-fork cutover. Both are set to the SAME height to satisfy the
    // SelectParams invariant (reset_height == cv_binding_activation_height).
    // Hard-refused on any non-regtest chain — mainnet/testnet activation is set
    // exclusively in chainparams, never via a CLI flag.
    if (shielded_epoch_reset_override >= 0) {
        if (chain != dinero::Chain::REGTEST) {
            std::cerr << "[FATAL] --consensus-shielded-epoch-reset-height is REGTEST-only\n";
            return 1;
        }
        auto& mp = dinero::MutableParams();
        const auto h = static_cast<uint32_t>(shielded_epoch_reset_override);
        mp.shielded_cv_binding_activation_height = h;
        mp.shielded_epoch_reset_height = h;
        // Re-validate the invariant SelectParams enforced before this override
        // ran: reset == cv-binding (held by construction above) AND cv-binding
        // >= input-binding. The override must not place the cutover below
        // input-binding and re-open the unbound-cv window the reset closes.
        if (h < mp.shielded_input_binding_activation_height) {
            std::cerr << "[FATAL] --consensus-shielded-epoch-reset-height=" << h
                      << " must be >= shielded_input_binding_activation_height="
                      << mp.shielded_input_binding_activation_height << "\n";
            return 1;
        }
        std::cout << "[Network] REGTEST: shielded epoch reset + cv-binding forced at height "
                  << shielded_epoch_reset_override << " (test-only)\n";
    }

    // REGTEST-only paired spend-authority activation and epoch reset. Keeping
    // these in one flag makes an activation-without-reset configuration
    // unreachable from integration tests and operator command lines.
    if (shielded_spend_auth_override >= 0) {
        if (chain != dinero::Chain::REGTEST) {
            std::cerr << "[FATAL] --consensus-shielded-spend-auth-height is REGTEST-only\n";
            return 1;
        }
        auto& mp = dinero::MutableParams();
        const auto h = static_cast<uint32_t>(shielded_spend_auth_override);
        if (h <= mp.shielded_cv_binding_activation_height ||
            h == mp.shielded_epoch_reset_height) {
            std::cerr << "[FATAL] --consensus-shielded-spend-auth-height=" << h
                      << " must be strictly after the cv-binding reset\n";
            return 1;
        }
        mp.shielded_spend_auth_activation_height = h;
        mp.shielded_spend_auth_epoch_reset_height = h;
        // Regtest rehearses the wallet-format cutover at the same boundary.
        // The parameters remain separately named so a production rollout can
        // stage wallet readiness after the consensus spend-authority fork.
        mp.shielded_outgoing_recovery_activation_height = h;
        std::cout << "[Network] REGTEST: spend authority + distinct epoch reset "
                     "+ outgoing recovery forced at height " << h
                  << " (test-only)\n";
    }
    if (compact_regtest_override >= 0) {
        auto& mp = dinero::MutableParams();
        if (chain != dinero::Chain::REGTEST ||
            mp.shielded_spend_auth_activation_height == UINT32_MAX ||
            compact_regtest_override <= mp.shielded_spend_auth_activation_height) {
            std::cerr << "Compact override requires REGTEST and a height after the Auth reset\n";
            return 1;
        }
        mp.shielded_compact_activation_height = static_cast<uint32_t>(compact_regtest_override);
        std::cout << "[Network] EXPERIMENTAL REGTEST compact proofs at height "
                  << compact_regtest_override << "\n";
    }
    if (private_covenant_override >= 0) {
        auto& mp = dinero::MutableParams();
        if (chain != dinero::Chain::REGTEST || mp.shielded_spend_auth_activation_height == UINT32_MAX ||
            private_covenant_override < mp.shielded_spend_auth_activation_height) {
            std::cerr << "Private covenant override requires REGTEST and active Auth policy\n"; return 1;
        }
        mp.shielded_private_covenant_activation_height = static_cast<uint32_t>(private_covenant_override);
    }


    // REGTEST-only state_commitment_v1 overrides, same discipline as the
    // shielded overrides above: hard-refused off regtest; mainnet/testnet
    // activation moves only through chainparams + the recorded governance
    // order (burial policy, fail-closed wiring, forged-snapshot rejection,
    // human review, THEN height selection).
    if (sixty_second_height_override >= 0) {
        if (chain != dinero::Chain::REGTEST) {
            std::cerr << "--consensus-sixty-second-height is REGTEST-only\n";
            return 1;
        }
        dinero::MutableParams().sixty_second_activation_height =
            static_cast<uint32_t>(sixty_second_height_override);
    }
    if (contextual_locks_height_override >= 0) {
        if (chain != dinero::Chain::REGTEST) {
            std::cerr << "--consensus-contextual-locks-height is REGTEST-only\n"; return 1;
        }
        dinero::MutableParams().contextual_locks_activation_height =
            static_cast<uint32_t>(contextual_locks_height_override);
    }
    if (state_commitment_height_override >= 0) {
        if (chain != dinero::Chain::REGTEST) {
            std::cerr << "[FATAL] --consensus-state-commitment-height is REGTEST-only\n";
            return 1;
        }
        auto& mp = dinero::MutableParams();
        mp.state_commitment_activation_height =
            static_cast<uint32_t>(state_commitment_height_override);
        std::cout << "[Network] REGTEST: state commitment activation forced to height "
                  << mp.state_commitment_activation_height
                  << (mp.state_commitment_activation_height == UINT32_MAX
                          ? " (dormant)" : "")
                  << " (test-only)\n";
    }
    if (state_commitment_burial_override >= 0) {
        if (chain != dinero::Chain::REGTEST) {
            std::cerr << "[FATAL] --consensus-state-commitment-burial-depth is REGTEST-only\n";
            return 1;
        }
        dinero::MutableParams().state_commitment_burial_depth =
            static_cast<uint32_t>(state_commitment_burial_override);
        std::cout << "[Network] REGTEST: state commitment burial depth forced to "
                  << state_commitment_burial_override << " (test-only)\n";
    }

    if (joint_release_height_override >= 0) {
        // Do not silently override individually supplied heights: a typo must
        // not produce a different network/profile than the operator requested.
        if (chain != dinero::Chain::REGTEST || compact_regtest_override >= 0 ||
            sixty_second_height_override >= 0) {
            std::cerr << "Joint release override requires REGTEST and no individual compact/timing overrides\n";
            return 1;
        }
        try {
            dinero::consensus::ConfigureReleaseV8113(dinero::MutableParams(),
                static_cast<uint32_t>(joint_release_height_override));
        } catch (const std::exception& error) {
            std::cerr << error.what() << "\n"; return 1;
        }
    }

    if (regtest_enforce_pow) {
        try {
            const auto profile = dinero::daemon::SelectRegtestPowProfile(startup_datadir, dinero::MutableParams(), private_light_regtest);
            std::cout << "[Network] REGTEST PoW/ASERT enforced; profile " << profile << "\n";
        } catch (const std::exception& error) {
            std::cerr << error.what() << "\n";
            return 1;
        }
    }

    // Consensus crypto precondition. Shielded validation fails closed when the
    // Pedersen generators are unavailable, so a node that cannot derive them
    // would reject every shielded bundle at or above the input-binding
    // activation height and fork itself off the network while still looking
    // healthy. Derivation is a one-shot std::call_once, so it cannot recover
    // later — refuse to start instead, which is the only loud failure available.
    {
        std::string generator_error;
        if (!dinero::consensus::shielded::CheckPedersenGeneratorsStartupPrecondition(
                &generator_error)) {
            std::cerr << "[FATAL] " << generator_error << "\n";
            return 1;
        }
        std::cout << "[Consensus] Pedersen value-commitment generator ready\n";
    }

    // Initialize P2P network magic from chainparams (single source of truth).
    // src/consensus/chainparams_impl.cpp owns the per-chain magic value;
    // SelectParams() above made the correct one active. The hardcoded
    // p2p::NetworkMagic::* constants at the top of this file remain for
    // legacy callers that haven't migrated yet — they MUST match
    // chainparams; the drift test in tests/integration/test_network_magic_sync.sh
    // fails the build if they don't.
    p2p::g_magic = dinero::Params().magic;
    std::cout << "[P2P] Network magic: 0x" << std::hex << p2p::g_magic << std::dec
              << " (" << dinero::ChainToString(chain) << ", from chainparams)\n";
    std::cout << "\n";

    std::cout << "[DaemonApp] Starting Dinero daemon with service architecture...\n";
    std::cout << "\n";

    // Create and initialize the daemon application. Maintenance reindexing
    // builds a fresh temporary ChainDB itself. Running it in the fresh-store
    // bootstrap would replay the full archive a second time, and a failed
    // first replay would be silently retried by the real application below.
    // On a wallet recovery folder this short run stays off the network: the
    // records it writes can only be written at height 0, and a block arriving
    // in that window would leave the store without them for good.
    const bool recovery_folder_start = !startup_datadir.empty() &&
        !dinero::daemon::RecoveryTargetState(startup_datadir).empty();
    const auto run_fresh_store_bootstrap = [&](bool repeat) {
        std::vector<char*> args(argv, argv + argc);
        std::string offline = "--p2p.offline=1";
        if (recovery_folder_start) args.push_back(offline.data());
        dinero::DaemonApp bootstrap;
        if (datadir_guard.IsHeld()) bootstrap.SetLockedDatadir(datadir_guard);
        bootstrap.SetAutomaticStorageUpgrade(true);
        bootstrap.SetFreshStoreBootstrapOnly(true);
        bootstrap.SetRepeatFreshStoreBootstrap(repeat);
        const bool ready = bootstrap.Init(static_cast<int>(args.size()), args.data());
        if (ready && bootstrap.FreshStoreCreated()) {
            if (bootstrap.Start()) (void)bootstrap.PersistFreshStoreGenesisRecords();
            bootstrap.Stop();
        }
        return ready;
    };
    if (!do_reindex && !do_reindex_chainstate) {
        // A brand-new datadir: one short run writes the genesis records the
        // storage upgrade needs, so the real start below upgrades it at once
        // instead of reaching Orchard activation on the legacy layout.
        const bool bootstrap_ready = run_fresh_store_bootstrap(false);
        // On a wallet recovery folder a refused initialisation (for example
        // snapshot settings in its configuration) ends the start here, before
        // the conversion below can change anything in the folder.
        if (!bootstrap_ready && !startup_datadir.empty() &&
            !dinero::daemon::RecoveryTargetState(startup_datadir).empty()) {
            std::cerr << "[FATAL] Failed to initialize daemon\n";
            return 1;
        }
        if (StoppedWhileStarting()) return 0;
    }
    // A recovery target must run on the v3 wallet index: that is the only
    // route that rebuilds a copied wallet's history from the chain. A new
    // folder is created with a v2 index (by the bootstrap above on its first
    // start), so convert it here, before any service starts. It is the same
    // checked offline upgrade as --upgrade-wallet-index-v3. If it cannot be
    // done the node does not start: running this folder on v2 would sync for
    // days and then refuse every copied wallet.
    if (!startup_datadir.empty() &&
        dinero::daemon::RecoveryTargetState(startup_datadir) == "complete") {
        // The chain store must be on the separated shielded-state layout
        // before Orchard activation, or the node stops at the activation
        // parent. An ordinary folder gets that upgrade from its first real
        // start; a wallet index v3 start skips it, because a v3 folder is
        // normally made from a full archive that already has it. A recovery
        // folder is v3 from its first start, so the upgrade is done here,
        // before the index is converted. (Found by a full sync: without this a
        // recovery folder stopped at the block before activation.)
        {
            std::string storage_detail;
            auto storage = dinero::DaemonApp::PrepareRecoveryFolderStorage(startup_datadir, storage_detail);
            // An earlier first start created the store and then failed or was
            // cut short before its genesis records were written (the old node
            // still held the ports, a kill). The store is no longer brand-new,
            // so nothing would ever write them and this folder could never
            // start. Run that step once more, then ask again. It writes only
            // at height 0, so a store with a chain is not touched.
            if (storage == dinero::DaemonApp::RecoveryStorage::Refused &&
                storage_detail.find("missing required record") != std::string::npos) {
                std::cout << "[WalletRecovery] Finishing the first-start set-up of this folder's chain storage...\n";
                (void)run_fresh_store_bootstrap(true);
                storage_detail.clear();
                storage = dinero::DaemonApp::PrepareRecoveryFolderStorage(startup_datadir, storage_detail);
            }
            if (storage == dinero::DaemonApp::RecoveryStorage::Refused) {
                std::cerr << "[FATAL] Wallet recovery folder: chain storage could not be prepared for "
                             "private payments (" << storage_detail << "); not starting.\n";
                return 1;
            }
            std::cout << "[WalletRecovery] Chain storage for private payments: "
                      << (storage == dinero::DaemonApp::RecoveryStorage::Upgraded ? "upgraded" : "no change")
                      << " (" << storage_detail << ")\n";
        }
        const auto index_path = std::filesystem::path(startup_datadir) / "blockchain" / "utxo";
        std::optional<int64_t> index_version;
        try { index_version = dinero::ReadWalletIndexSchemaVersionReadOnly(index_path); }
        catch (const std::exception& error) {
            std::cerr << "[FATAL] Wallet recovery folder: wallet index cannot be read: " << error.what() << "\n";
            return 1;
        }
        if (!index_version) {
            std::cerr << "[FATAL] Wallet recovery folder has no wallet index after initialisation; not starting.\n";
            return 1;
        }
        if (*index_version == 2) {
            std::string datadir_arg = startup_datadir;
            std::vector<std::string> owned = {"dinerod", "--upgrade-wallet-index-v3", "--datadir", datadir_arg};
            if (use_regtest) owned.push_back("--regtest");
            if (use_testnet) owned.push_back("--testnet");
            // The upgrade checks the node's profile; it must read the same
            // configuration file this start was given.
            for (int i = 1; i < argc; ++i) {
                const std::string arg = argv[i];
                if ((arg == "--conf" || arg == "-conf") && i + 1 < argc) {
                    owned.push_back("--conf"); owned.push_back(argv[i + 1]); break;
                }
                if (arg.rfind("--conf=", 0) == 0 || arg.rfind("-conf=", 0) == 0) {
                    owned.push_back("--conf"); owned.push_back(arg.substr(arg.find('=') + 1)); break;
                }
            }
            std::vector<char*> upgrade_argv;
            for (auto& item : owned) upgrade_argv.push_back(item.data());
            std::cout << "[WalletRecovery] Preparing this folder to rebuild wallet history (wallet index v3)...\n";
            if (RunOfflineWalletIndexV3Upgrade(datadir_guard, int(upgrade_argv.size()), upgrade_argv.data(), false) != 0) {
                std::cerr << "[FATAL] Wallet recovery folder could not be prepared (wallet index v3); not starting.\n";
                return 1;
            }
        } else if (*index_version != 3) {
            std::cerr << "[FATAL] Wallet recovery folder has an unknown wallet index version; not starting.\n";
            return 1;
        }
    }
    dinero::DaemonApp app;
    if (datadir_guard.IsHeld()) app.SetLockedDatadir(datadir_guard);
    app.SetAutomaticStorageUpgrade(true);  // legacy store -> separated shielded-state layout before Orchard

    app.GetContext().request_shutdown = []() {
        g_shutdown_requested.store(true);
    };

    // Initialize with command-line arguments (DaemonApp will parse and inject into ConfigService)
    if (!app.Init(argc, argv)) {
        if (StoppedWhileStarting()) return 0;
        std::cerr << "[FATAL] Failed to initialize daemon\n";
        return 1;
    }

    // Init() resets DaemonContext, so apply command-line/env config afterward.
    app.GetContext().wallet_socket_port = wallet_socket_port;

    std::cout << "\n";

    if (!app.Start()) {
        const bool stopped = StoppedWhileStarting();
        if (!stopped) std::cerr << "[FATAL] Failed to start daemon\n";
        app.Stop();
        return stopped ? 0 : 2;
    }

    // ✅ BRIDGE PATTERN STATUS: Week 5 - Wallet bridge removed
    // - ChainstateService::Init() sets dinero::legacy::g_chain_db_direct() and dinero::legacy::g_utxo_set_direct() (still required)
    // - WalletService::Init() NO LONGER sets dinero::legacy::g_wallet_manager() (removed Week 5)
    // - P2PService::Init() NO LONGER sets dinero::legacy::g_peer_manager() (removed Week 4)
    // - Services clear globals in Stop() for clean shutdown
    // 
    // NOTE: Chainstate bridge still active for legacy code compatibility
    // All active RPC handlers now use ExecutionContext.daemon
    std::cout << "[Bridge] Chainstate bridge active (legacy compatibility)\n";

    std::cout << "\n";
    std::cout << "========================================\n";
    if (running_as_windows_service) {
        std::cout << "Dinero daemon is running as a Windows service\n";
        std::cout << "Use Service Control Manager to stop\n";
    } else {
        std::cout << "Dinero daemon is running\n";
        std::cout << "Press Ctrl+C to stop\n";
    }
    std::cout << "========================================\n";
    std::cout << "\n" << std::flush;

    // Main event loop - wait for shutdown signal
    while (!g_shutdown_requested) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "\n";
    const auto shutdown_start = ShutdownClock::now();
    LogShutdownPhase("interrupting", shutdown_start, "main loop observed shutdown request");
    std::cout << "[Shutdown] Stopping services...\n";

    // Watchdog: if Stop() hangs for >30s, force exit
    std::thread watchdog([] {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        std::cerr << "[Shutdown] WATCHDOG: Shutdown stuck for >30s, forcing exit\n";
        _exit(1);
    });
    watchdog.detach();

    app.Stop();

    LogShutdownPhase("shutdown_complete", shutdown_start, "main returning cleanly");
    std::cout << "[Shutdown] Clean shutdown complete\n";
    return 0;
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
    if (HasWindowsServiceFlag(argc, argv)) {
        return RunWindowsService(argc, argv);
    }
#endif
    return RunDaemonMain(argc, argv, false);
}
