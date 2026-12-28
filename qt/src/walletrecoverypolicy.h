#pragma once

// Decisions behind the desktop "Recover existing wallets" flow.
//
// A data folder that was started from an older snapshot cannot rebuild a
// wallet's history. Recovery copies the wallets into a separate folder that
// syncs the whole chain from the first block; dinerod does the copying
// (--adopt-wallets-status / --adopt-wallets) and marks that folder as a
// recovery target. This header holds everything the app decides from that
// output, in plain C++ so the default (non-Qt) test build covers it.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dinero::qt {

// Marker file dinerod writes into a recovery target folder.
inline constexpr char kWalletRecoveryTargetMarker[] = "wallet_recovery_target_v1";

// The only status format this app understands.
inline constexpr char kAdoptWalletsStatusVersionLine[] = "adopt_wallets_status_version=1";

enum class AdoptWalletsResult { Ready, Adopted, AlreadyAdopted, Refused };

struct AdoptWalletEntry {
    std::string id;
    bool locked = false;
    bool p2mr = false;
    std::uint64_t bytes = 0;
    std::string name;
};

struct AdoptWalletsStatus {
    AdoptWalletsResult result = AdoptWalletsResult::Refused;
    std::string reason;  // set only when refused
    std::string detail;  // optional file or wallet the reason is about
    bool recoveryTarget = false;
    bool targetHasChain = false;
    std::uint64_t requiredFreeBytes = 0;
    std::uint64_t targetFreeBytes = 0;
    // Files of earlier deleted wallets that stay in the old folder and are
    // not copied (dinerod's left_behind=N; 0 when the line is absent).
    std::uint64_t leftBehind = 0;
    std::vector<AdoptWalletEntry> wallets;
};

// True when the old folder keeps data the copy does not take along, so the
// user must keep that folder. Notes of deleted wallets can hold funds that
// the recovery phrase cannot rebuild.
bool OldFolderStillHoldsData(const AdoptWalletsStatus& status);

// Parses dinerod's machine-readable adoption output. Lines that are not part
// of the format (log lines on a merged stream) are ignored. Returns nullopt on
// any doubt: missing or different version line, unknown result, a refusal
// without a reason, a malformed number or wallet line, or a wallet count that
// does not match the wallet lines. A trailing '\r' (Windows) is accepted.
std::optional<AdoptWalletsStatus> ParseAdoptWalletsStatus(std::string_view output);

// What the recovery dialog does next with a parsed status.
enum class RecoveryNextStep {
    Proceed,              // copy can start into this folder
    ChooseAnotherFolder,  // the chosen target folder cannot be used
    Stop,                 // the old folder or the situation needs support
    Done,                 // wallets are already in the target folder
};
RecoveryNextStep NextRecoveryStep(const AdoptWalletsStatus& status);

// Contents of a recovery target marker. dinerod treats any marker that does
// not say "complete" as an unfinished copy, and so does the app.
enum class RecoveryMarkerState { Unfinished, Complete };
struct RecoveryMarker {
    RecoveryMarkerState state = RecoveryMarkerState::Unfinished;
    std::string source;  // old data folder the wallets were copied from
    // How many wallets were copied. 0 is a folder made to read the whole chain
    // before its first wallet exists; unknown when the line is missing or bad.
    std::optional<std::uint64_t> wallets;
};
RecoveryMarker ParseRecoveryMarker(std::string_view contents);

// The text of the first line dinerod's log starts with "[FATAL] ", without
// that prefix; empty when there is none. A node that refuses to start (for
// example a recovery folder it cannot prepare) says why on such a line.
std::string FirstDaemonFatalLine(std::string_view log);

// What a fatal line (as returned above) is about, so the app can say what to
// do next. Only dinerod's recovery-folder storage refusal is recognised:
// "Wallet recovery folder: chain storage could not be prepared ... (<detail>)".
enum class DaemonFatalKind { Other, RecoveryStorageNoSpace, RecoveryStorageRefused };
DaemonFatalKind ClassifyDaemonFatal(std::string_view fatal);

// How fast the node is adding blocks, measured over the last few minutes, for
// a progress line during a long sync. No time estimate is derived from it on
// purpose: speed changes a lot over a sync and depends mostly on the disk.
class SyncRate {
public:
    void Add(int64_t nowMs, int64_t blocks);
    // Blocks per minute over the window ending at the newest sample, once the
    // samples span at least a minute; nothing otherwise.
    std::optional<double> BlocksPerMinute() const;
private:
    static constexpr int64_t kWindowMs = 5 * 60 * 1000;
    std::vector<std::pair<int64_t, int64_t>> samples_;  // (time ms, blocks)
};

}  // namespace dinero::qt
