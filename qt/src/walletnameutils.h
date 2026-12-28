#pragma once

#include <QString>
#include <QStringList>

class QJsonObject;

QString normalizeWalletName(const QString& rawName);
QString validateWalletNameInput(const QString& rawName, QString* normalizedName = nullptr);

// A wallet name as it goes into a per-wallet file name or settings key:
// ASCII is left as it is (each caller then applies its own character rule,
// unchanged, so English names keep the keys they always had), and every
// other character becomes ".u<hex code point>." so names in any script stay
// apart. Wallet names never contain '.', so no name can collide with one.
QString encodeWalletNameForScope(const QString& name);

// A scope that fits in maxLength: returned as it is when short enough,
// otherwise its start plus '-' and 16 hex characters of its SHA-256, so
// long names stay distinct. ASCII wallet names (64 characters at most)
// never reach the limits used, so their files and keys are unchanged.
QString capWalletScope(const QString& scope, int maxLength);

// A wallet name as it goes into a per-wallet file name (the transaction
// tracker's and the advisory banner's files): encoded as above, anything but
// [A-Za-z0-9._-] made '_', capped at 200 characters to leave room for the
// longest prefix and ".json" within the 255-byte file name limit. Empty for
// an empty name. One function, so both keep naming the same files.
QString walletScopeFileComponent(const QString& walletScope);

// Key of a wallet's vault withdrawal journal in the settings.
QString vaultJournalKeyForWalletName(const QString& walletName);

// Settings group for a wallet's shielded address book and journals.
QString shieldedSettingsWalletScope(const QString& walletName);

// Settings key of a wallet's private covenant operation journal.
QString privateCovenantJournalKey(const QString& dataDir, const QString& walletName);

// Restoring never replaces a wallet. Returns base (normalized) when it is free,
// otherwise "base restored", "base restored 2", ... within the 64-character limit.
// Names are compared case-insensitively after normalization.
QString uniqueRestoreName(const QString& base, const QStringList& existing);

enum class RestoreErrorKind { None, NameExists, NeedsFullHistory, Other };
// Classifies a wallet.restore error; NameExists means the daemon refused to overwrite,
// NeedsFullHistory that this node started from a snapshot and lacks the older blocks.
RestoreErrorKind classifyRestoreError(const QString& error);

// What to tell the user after a NeedsFullHistory refusal.
QString restoreNeedsFullHistoryText();

// The question asked before a restore. A phrase restores Taproot and P2MR
// addresses; the restore checks P2MR addresses until 20 in a row are unused.
QString restoreConfirmationText(const QString& walletName);

// A wallet.restore reply that succeeded but carries "p2mr_error" (its P2MR
// addresses were not all recovered) or rescan_success=false (its chain rescan
// failed). Returns the warning to show the user, or an empty string. Asks the
// user to lock the wallet only when the reply carries wallet_left_unlocked.
QString restoreReplyWarning(const QString& walletName, const QJsonObject& reply);

// The lasting status of a restore from the phrase, from wallet.getwalletinfo
// ("restore_recovery"): shown on the Wallet page until it is complete, and
// once when it is. Empty text when the wallet has no restore status.
struct RestoreRecoveryNotice {
  QString text;
  bool warning = false;   // something needs the user's action
  bool complete = false;  // the restore has finished finding the wallet's funds
};
RestoreRecoveryNotice restoreRecoveryNotice(const QJsonObject& walletInfo);

// Settings key recording that a wallet's completed restore was shown.
QString restoreCompleteSeenKey(const QString& walletName);

// A name is safe to delete only after the node confirmed that this wizard
// created the wallet. A timeout leaves ownership unknown: the same name may
// already belong to an existing wallet, so preserve it for manual recovery.
inline bool keepRollbackCandidateAfterRpc(bool daemonResponded, bool success) {
  return daemonResponded && success;
}
