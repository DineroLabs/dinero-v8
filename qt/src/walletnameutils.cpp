#include "walletnameutils.h"

#include <QCoreApplication>
#include <QStringList>
#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QRegularExpression>

namespace {

QStringList reservedWalletNames() {
  return {
    QStringLiteral("CON"),
    QStringLiteral("PRN"),
    QStringLiteral("AUX"),
    QStringLiteral("NUL"),
    QStringLiteral("COM1"),
    QStringLiteral("COM2"),
    QStringLiteral("COM3"),
    QStringLiteral("COM4"),
    QStringLiteral("COM5"),
    QStringLiteral("COM6"),
    QStringLiteral("COM7"),
    QStringLiteral("COM8"),
    QStringLiteral("COM9"),
    QStringLiteral("LPT1"),
    QStringLiteral("LPT2"),
    QStringLiteral("LPT3"),
    QStringLiteral("LPT4"),
    QStringLiteral("LPT5"),
    QStringLiteral("LPT6"),
    QStringLiteral("LPT7"),
    QStringLiteral("LPT8"),
    QStringLiteral("LPT9"),
  };
}

} // namespace

QString normalizeWalletName(const QString& rawName) {
  QString filtered;
  filtered.reserve(rawName.size());

  for (const QChar ch : rawName) {
    if (ch.isLetterOrNumber() || ch == QChar(' ') || ch == QChar('_') || ch == QChar('-')) {
      filtered.append(ch);
    }
  }

  filtered = filtered.simplified();
  if (filtered.isEmpty()) {
    return filtered;
  }

  if (reservedWalletNames().contains(filtered.toUpper())) {
    filtered.append(QChar('_'));
  }

  return filtered;
}

QString encodeWalletNameForScope(const QString& name) {
  QString out;
  out.reserve(name.size());
  for (const char32_t cp : name.toUcs4()) {
    if (cp < 0x80) {
      out.append(QChar(static_cast<char16_t>(cp)));
    } else {
      out.append(QStringLiteral(".u%1.").arg(static_cast<uint>(cp), 0, 16));
    }
  }
  return out;
}

QString capWalletScope(const QString& scope, int maxLength) {
  if (scope.size() <= maxLength) return scope;
  const QString digest = QString::fromLatin1(
      QCryptographicHash::hash(scope.toUtf8(), QCryptographicHash::Sha256).toHex().left(16));
  return scope.left(maxLength - 17) + QLatin1Char('-') + digest;
}

QString walletScopeFileComponent(const QString& walletScope) {
  QString scope = encodeWalletNameForScope(walletScope.trimmed());
  if (scope.isEmpty()) return QString();
  scope.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]")), QStringLiteral("_"));
  return capWalletScope(scope, 200);
}

QString vaultJournalKeyForWalletName(const QString& walletName) {
  QString scope = encodeWalletNameForScope(walletName.trimmed());
  if (scope.isEmpty()) scope = QStringLiteral("wallet");
  scope.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.:-]+")), QStringLiteral("_"));
  return QStringLiteral("wallet:%1").arg(capWalletScope(scope, 96));
}

QString shieldedSettingsWalletScope(const QString& walletName) {
  QString scope = walletName.trimmed();
  if (scope.isEmpty()) return QStringLiteral("no-wallet");
  scope.replace(QStringLiteral("/"), QStringLiteral("_"));
  scope.replace(QStringLiteral("\\"), QStringLiteral("_"));
  return scope;
}

QString privateCovenantJournalKey(const QString& dataDir, const QString& walletName) {
  const QByteArray key = dataDir.toUtf8() + QByteArray(1, '\0') + walletName.toUtf8();
  return QStringLiteral("privateCovenant/") +
         QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex()) +
         QStringLiteral("/operation");
}

QString validateWalletNameInput(const QString& rawName, QString* normalizedName) {
  const QString normalized = normalizeWalletName(rawName);
  if (normalizedName) {
    *normalizedName = normalized;
  }

  if (rawName.trimmed().isEmpty()) {
    return QCoreApplication::translate("WalletRecovery", "Enter a wallet name.");
  }

  if (normalized.isEmpty()) {
    return QCoreApplication::translate("WalletRecovery", "Wallet name must contain letters, numbers, spaces, '-' or '_'.");
  }

  if (normalized.size() > 64) {
    return QCoreApplication::translate("WalletRecovery", "Wallet name must be 64 characters or fewer.");
  }

  return {};
}

QString uniqueRestoreName(const QString& base, const QStringList& existing) {
  const QString b = normalizeWalletName(base);
  auto taken = [&](const QString& name) {
    for (const QString& e : existing) {
      if (normalizeWalletName(e).compare(name, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
  };
  if (!b.isEmpty() && !taken(b)) return b;
  for (int i = 1; i < 100; ++i) {
    const QString suffix = i == 1 ? QStringLiteral(" restored") : QStringLiteral(" restored %1").arg(i);
    const QString candidate = normalizeWalletName(b.left(64 - suffix.size()) + suffix);
    if (!taken(candidate)) return candidate;
  }
  return normalizeWalletName(QStringLiteral("Restored %1").arg(QDateTime::currentSecsSinceEpoch()));
}

QString restoreConfirmationText(const QString& walletName) {
  return QCoreApplication::translate("WalletRecovery",
           "Restore seed phrase into wallet '%1'?\n\n"
           "This creates a new named wallet for migration or recovery.\n"
           "If you already have this wallet locally, cancel and use Load + Unlock + Rescan instead.\n"
           "The seed phrase restores your Taproot and P2MR addresses and their funds. "
           "The restore keeps checking P2MR addresses until it finds 20 unused in a row. "
           "P2MR keys imported from a separate seed are not in the phrase: restore those from "
           "your wallet backup.\n\n"
           "Continue with restore?")
      .arg(walletName);
}

namespace {
QString jsonText(const QJsonValue& value) {
  if (value.isUndefined() || value.isNull()) return QString();
  QString text = value.isString() ? value.toString().trimmed()
      : value.isObject() ? QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact))
      : value.isArray() ? QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact))
      : value.toVariant().toString();
  return text.isEmpty() ? QStringLiteral("unknown error") : text;
}
}  // namespace

QString restoreReplyWarning(const QString& walletName, const QJsonObject& reply) {
  const QString p2mrError = jsonText(reply.value(QStringLiteral("p2mr_error")));
  const bool rescanFailed = reply.value(QStringLiteral("rescan_success")).isBool() &&
                            !reply.value(QStringLiteral("rescan_success")).toBool();
  if (p2mrError.isEmpty() && !rescanFailed) return QString();
  QStringList parts;
  if (!p2mrError.isEmpty()) {
    parts << QCoreApplication::translate("WalletRecovery",
               "Wallet '%1' was restored, but its P2MR addresses were not recovered (%2).\n\n"
               "Your Taproot addresses are restored. To recover P2MR funds, open Wallet, unlock it, "
               "then click Rescan Wallet.")
               .arg(walletName, p2mrError);
    if (reply.value(QStringLiteral("wallet_left_unlocked")).toBool())
      parts << QCoreApplication::translate("WalletRecovery", "The wallet is still unlocked. Lock it now in Wallet.");
  }
  if (rescanFailed) {
    QString rescanError = jsonText(reply.value(QStringLiteral("rescan_error")));
    parts << QCoreApplication::translate("WalletRecovery", "Wallet '%1' was restored, but its chain rescan failed%2, so its balance and "
                            "history may be incomplete. Open Wallet and click Rescan Wallet.")
               .arg(walletName, rescanError.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(rescanError));
  }
  return parts.join(QStringLiteral("\n\n"));
}

RestoreRecoveryNotice restoreRecoveryNotice(const QJsonObject& walletInfo) {
  const QJsonObject recovery = walletInfo.value(QStringLiteral("restore_recovery")).toObject();
  const QString state = recovery.value(QStringLiteral("state")).toString();
  const QString detail = recovery.value(QStringLiteral("detail")).toString().trimmed();
  const bool p2mrUnavailable = recovery.value(QStringLiteral("p2mr_unavailable")).toBool();
  RestoreRecoveryNotice notice;
  if (state == QStringLiteral("complete")) {
    notice.complete = true;
    notice.text = QCoreApplication::translate("WalletRecovery", "✅ Restore complete: this wallet's history and its P2MR addresses were "
                                 "checked, up to 20 unused in a row.");
  } else if (state == QStringLiteral("waiting_for_unlock")) {
    notice.warning = true;
    notice.text = QCoreApplication::translate("WalletRecovery", "🔒 Restore not finished: unlock this wallet so it can find its history and "
                                 "P2MR funds. Balances may be incomplete until then.");
  } else if (state == QStringLiteral("in_progress")) {
    notice.text = QCoreApplication::translate("WalletRecovery", "⏳ Restore in progress: finding this wallet's history and P2MR funds. "
                                 "Balances may be incomplete until it finishes.");
  } else if (state == QStringLiteral("interrupted")) {
    notice.warning = true;
    notice.text = QCoreApplication::translate("WalletRecovery", "⚠️ The restore stopped before it finished finding this wallet's funds. "
                                 "Unlock the wallet if it is locked, then click Rescan Wallet to finish it.");
  } else if (state == QStringLiteral("incomplete")) {
    notice.warning = true;
    if (p2mrUnavailable) {
      notice.text = QCoreApplication::translate("WalletRecovery", "⚠️ This wallet's P2MR funds cannot be recovered from its phrase: it has "
                                   "no P2MR master. Restore them from your wallet backup.");
    } else {
      notice.text = QCoreApplication::translate("WalletRecovery", "⚠️ The restore did not recover everything%1. Unlock the wallet if it is "
                                   "locked, then click Rescan Wallet.")
                        .arg(detail.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(detail));
    }
  }
  return notice;
}

QString restoreCompleteSeenKey(const QString& walletName) {
  QString scope = encodeWalletNameForScope(walletName.trimmed());
  if (scope.isEmpty()) scope = QStringLiteral("wallet");
  scope.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.:-]+")), QStringLiteral("_"));
  return QStringLiteral("restoreRecovery/completeSeen/%1").arg(capWalletScope(scope, 96));
}

RestoreErrorKind classifyRestoreError(const QString& error) {
  const QString e = error.trimmed();
  if (e.isEmpty()) return RestoreErrorKind::None;
  if (e.startsWith(QStringLiteral("Wallet already exists"), Qt::CaseInsensitive) ||
      e.contains(QStringLiteral("cannot be overwritten"), Qt::CaseInsensitive) ||
      e.contains(QStringLiteral("database file already exists"), Qt::CaseInsensitive)) {
    return RestoreErrorKind::NameExists;
  }
  // Only this reason: the same refusal without it can come from a node that
  // has every block and is merely busy.
  if (e.contains(QStringLiteral("node was started from a snapshot"), Qt::CaseInsensitive))
    return RestoreErrorKind::NeedsFullHistory;
  return RestoreErrorKind::Other;
}

QString restoreNeedsFullHistoryText() {
  return QCoreApplication::translate("WalletRecovery",
      "Nothing was changed, and your coins are safe. This Dinero was set up from a snapshot so that it could "
      "start quickly. It does not have the older blocks that show which coins belong to your recovery words. "
      "The words have to be restored in a data folder that reads the whole chain from the first block. "
      "That takes many hours and about 32 GB of free space.");
}
