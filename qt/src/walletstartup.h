#pragma once

#include <QSettings>
#include <QString>

#include <functional>
#include <optional>

#include "walletrecoverypolicy.h"

namespace dinero::qt {

// Existing v8.2.8 preferences. A separate profile may have received funds
// since the old installation was first opened. Never merge those databases.
inline constexpr char kActiveDirAfterLegacySnapshotKey[] = "data/active_dir_after_legacy_snapshot_v1";
inline constexpr char kUsePreservedLegacyDirKey[] = "data/use_preserved_legacy_dir_v1";
inline constexpr char kRecoveredWalletDirKey[] = "data/recovered_wallet_dir_v1";

QString NewDesktopWalletFolder(const QString& parent, const QString& prefix);

struct WalletFolderStatus {
    enum class History { Missing, CurrentOrFull, Legacy, ShieldedRebuild } history;
    bool hasWallets;
};
std::optional<WalletFolderStatus> ParseWalletFolderStatus(const QString& output);
std::optional<RecoveryMarker> ReadWalletRecoveryMarker(const QString& folder);

struct WalletStartup {
    QString directory;    // empty on failure, never open a default as fallback
    QString problem;      // stable code, also for a separate older profile
    QString detail;
    bool leftBehind = false;
};

// Both callbacks are offline commands on the bundled node. No wallet file
// is opened by Qt. A successful recovery returns its checked destination.
using InspectFolder = std::function<std::optional<WalletFolderStatus>(const QString&)>;
using CopyWallets = std::function<WalletStartup(const QString& source, const QString& target)>;
WalletStartup SelectDesktopWallet(QSettings& settings, const QString& original,
                                  const InspectFolder& inspect, const CopyWallets& copy);

// The free space dinerod asks for before a folder reads the whole chain
// (kFullHistoryBytes in daemon/wallet_adoption.h).
inline constexpr quint64 kFullHistoryFolderBytes = 32ull << 30;

// Wallets restored from their words need every block, which a node started
// from a snapshot does not have. Makes a new empty folder next to `original`,
// marked so that its node reads the chain from the first block, and selects it
// for the next start. No existing folder is changed. Returns a problem code,
// empty on success; after a problem the selection is what it was.
QString SelectNewFullHistoryFolder(QSettings& settings, const QString& original, quint64 freeBytes);

// Run a checked adoption and remember the destination before starting it.
// A pending path alone is never permission to overwrite a directory.
using AdoptWalletsCommand = std::function<std::optional<AdoptWalletsStatus>(bool copy)>;
WalletStartup CopyDesktopWallets(QSettings& settings, const QString& source, const QString& target,
                                 const AdoptWalletsCommand& command);

} // namespace dinero::qt
