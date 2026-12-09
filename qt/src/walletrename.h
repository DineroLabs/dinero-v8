#pragma once

// What the desktop app does around wallet.rename for the state it keeps per
// wallet name itself (the node renames its own registry row and files).
// Plain functions over a QSettings and the data folder, so they are tested
// without a window.

#include <QSettings>
#include <QString>
#include <QList>
#include <QStringList>

namespace dinero::qt {

// In-flight operations recorded under walletName that a rename would cut
// off from their wallet: a vault withdrawal, a private transfer, a shield or
// unshield, or a private covenant operation. Empty when none. The app asks
// the user to finish these before renaming.
enum class PendingWalletOperation { VaultWithdrawal, PrivateTransfer, ShieldOrUnshield, PrivateCovenant };
QList<PendingWalletOperation> PendingWalletOperations(QSettings& settings, const QString& dataDir,
                                                     const QString& walletName);

// After the node renamed oldName to newName: moves the state the app keeps
// under the wallet name to newName (the shielded address book, tracked
// transactions, advisory events and acknowledgements). Anything already
// under newName is replaced: names are unique among wallets, so it can only
// belong to an earlier wallet of that name. Returns a line per item that
// could not be moved; empty when everything moved.
QStringList MoveWalletScopedState(QSettings& settings, const QString& dataDir, const QString& oldName,
                                  const QString& newName);

}  // namespace dinero::qt
