#include "walletrename.h"

#include "walletnameutils.h"

#include <QDir>
#include <QFile>

namespace dinero::qt {
namespace {

bool HasKeysUnder(QSettings& settings, const QString& group) {
    settings.beginGroup(group);
    const bool any = !settings.allKeys().isEmpty();
    settings.endGroup();
    return any;
}

}  // namespace

QList<PendingWalletOperation> PendingWalletOperations(QSettings& settings, const QString& dataDir,
                                                     const QString& walletName) {
    QList<PendingWalletOperation> pending;
    if (HasKeysUnder(settings, QStringLiteral("vault/withdrawalJournal/") + vaultJournalKeyForWalletName(walletName)))
        pending << PendingWalletOperation::VaultWithdrawal;
    const QString shielded = shieldedSettingsWalletScope(walletName);
    if (HasKeysUnder(settings, QStringLiteral("shielded/transferJournal/") + shielded))
        pending << PendingWalletOperation::PrivateTransfer;
    if (HasKeysUnder(settings, QStringLiteral("shielded/operationJournal/") + shielded))
        pending << PendingWalletOperation::ShieldOrUnshield;
    const QString covenant = privateCovenantJournalKey(dataDir, walletName);
    if (settings.contains(covenant) || HasKeysUnder(settings, covenant))
        pending << PendingWalletOperation::PrivateCovenant;
    return pending;
}

QStringList MoveWalletScopedState(QSettings& settings, const QString& dataDir, const QString& oldName,
                                  const QString& newName) {
    QStringList failed;

    // Shielded address book: copy every key, then drop the old group.
    const QString from = QStringLiteral("shielded/addressBook/") + shieldedSettingsWalletScope(oldName);
    const QString to = QStringLiteral("shielded/addressBook/") + shieldedSettingsWalletScope(newName);
    if (from != to) {
        settings.beginGroup(from);
        const QStringList keys = settings.allKeys();
        QList<QPair<QString, QVariant>> values;
        for (const QString& key : keys) values.append({key, settings.value(key)});
        settings.endGroup();
        if (!keys.isEmpty()) {
            settings.remove(to);
            for (const auto& [key, value] : values) settings.setValue(to + QLatin1Char('/') + key, value);
            settings.remove(from);
            settings.sync();
            if (settings.status() != QSettings::NoError) failed << QStringLiteral("the shielded address book");
        }
    }

    // Per-wallet files in the data folder.
    const QString oldPart = walletScopeFileComponent(oldName);
    const QString newPart = walletScopeFileComponent(newName);
    if (!oldPart.isEmpty() && !newPart.isEmpty() && oldPart != newPart) {
        const QDir dir(dataDir);
        for (const char* pattern : {"tracked_transactions_%1.json", "advisory_events_%1.json",
                                    "advisory_acknowledged_%1.json"}) {
            const QString source = dir.filePath(QString::fromLatin1(pattern).arg(oldPart));
            const QString target = dir.filePath(QString::fromLatin1(pattern).arg(newPart));
            if (!QFile::exists(source)) continue;
            QFile::remove(target);
            if (!QFile::rename(source, target)) failed << QDir::toNativeSeparators(source);
        }
    }
    return failed;
}

}  // namespace dinero::qt
