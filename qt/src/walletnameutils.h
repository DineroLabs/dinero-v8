#pragma once

#include <QString>
#include <QStringList>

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

// Key of a wallet's vault withdrawal journal in the settings.
QString vaultJournalKeyForWalletName(const QString& walletName);

// File-name part for a wallet's tracked transactions and advisory events
// (empty for no wallet).
QString walletScopeFileComponent(const QString& walletName);

// Settings group for a wallet's shielded address book and journals.
QString shieldedSettingsWalletScope(const QString& walletName);

// Settings key of a wallet's private covenant operation journal.
QString privateCovenantJournalKey(const QString& dataDir, const QString& walletName);

// Restoring never replaces a wallet. Returns base (normalized) when it is free,
// otherwise "base restored", "base restored 2", ... within the 64-character limit.
// Names are compared case-insensitively after normalization.
QString uniqueRestoreName(const QString& base, const QStringList& existing);

enum class RestoreErrorKind { None, NameExists, Other };
// Classifies a wallet.restore error; NameExists means the daemon refused to overwrite.
RestoreErrorKind classifyRestoreError(const QString& error);

// A name is safe to delete only after the node confirmed that this wizard
// created the wallet. A timeout leaves ownership unknown: the same name may
// already belong to an existing wallet, so preserve it for manual recovery.
inline bool keepRollbackCandidateAfterRpc(bool daemonResponded, bool success) {
  return daemonResponded && success;
}
