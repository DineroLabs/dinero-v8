#include <QtTest/QtTest>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include "../src/advisorybanner.h"
#include "../src/transactiontracker.h"
#include "../src/walletnameutils.h"
#include "../src/walletrename.h"

namespace {

TrackedTransaction makeTrackedTransaction(const QString& txid) {
    TrackedTransaction tx;
    tx.txid = txid;
    tx.status = TxStatus::Pending;
    tx.createdAt = QDateTime::currentDateTimeUtc();
    tx.address = QStringLiteral("din1ptest");
    tx.amountUna = 123456789;
    return tx;
}

QJsonObject makeTrackedTransactionJson(const QString& txid) {
    QJsonObject tx;
    tx["txid"] = txid;
    tx["is_incoming"] = false;
    tx["amount_una"] = 123456789;
    tx["address"] = QStringLiteral("din1ptest");
    tx["status"] = QStringLiteral("pending");
    tx["confirmations"] = 0;
    tx["change_address"] = QString();
    tx["change_amount_una"] = 0;
    tx["fee_paid_una"] = 0;
    tx["mempool_missing_polls"] = 0;
    tx["last_seen_in_mempool"] = QString();
    tx["created_at"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    tx["replaced_by_txid"] = QString();
    tx["status_reason"] = QString();
    tx["notified_confirmations"] = 0;
    tx["reservation_id"] = QStringLiteral("legacy-reservation");
    tx["selected_input_outpoints"] = QJsonArray();
    tx["selected_input_amounts_una"] = QJsonObject();
    return tx;
}

void writeJsonFile(const QString& path, const QJsonDocument& document) {
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate),
             qPrintable(QStringLiteral("Failed to open %1").arg(path)));
    file.write(document.toJson(QJsonDocument::Compact));
    file.close();
}

} // namespace

class WalletScopedStateTest : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void trackerIsolatesPerWalletState();
    void trackerMigratesLegacyStateOnce();
    void advisoryQueueIsolatesPerWalletState();
    void advisoryQueueMigratesLegacyStateOnce();
    void nonEnglishWalletNamesKeepTheirOwnState();
    void pendingOperationsBlockARename();
    void renameMovesTheAppStateToTheNewName();
    void longNonEnglishWalletNamesKeepTheirOwnState();
};

void WalletScopedStateTest::trackerIsolatesPerWalletState() {
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());

    TransactionTracker tracker(tempDir.path(), nullptr);
    tracker.setWalletScope(QStringLiteral("alice"));
    tracker.trackSend(makeTrackedTransaction(QStringLiteral("alice-tx")));
    tracker.stopPolling();

    QCOMPARE(static_cast<int>(tracker.transactions().size()), 1);
    QCOMPARE(tracker.transactions().front().txid, QStringLiteral("alice-tx"));

    tracker.setWalletScope(QStringLiteral("bob"));
    QCOMPARE(static_cast<int>(tracker.transactions().size()), 0);

    tracker.setWalletScope(QStringLiteral("alice"));
    tracker.stopPolling();
    QCOMPARE(static_cast<int>(tracker.transactions().size()), 1);
    QCOMPARE(tracker.transactions().front().txid, QStringLiteral("alice-tx"));
}

void WalletScopedStateTest::trackerMigratesLegacyStateOnce() {
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());

    QJsonObject root;
    root["schema_version"] = 1;
    root["transactions"] = QJsonArray{makeTrackedTransactionJson(QStringLiteral("legacy-tx"))};
    const QString legacyPath = tempDir.path() + QStringLiteral("/tracked_transactions.json");
    writeJsonFile(legacyPath, QJsonDocument(root));
    QVERIFY(QFile::exists(legacyPath));

    TransactionTracker tracker(tempDir.path(), nullptr);
    tracker.setWalletScope(QStringLiteral("alice"));
    tracker.stopPolling();

    QCOMPARE(static_cast<int>(tracker.transactions().size()), 1);
    QCOMPARE(tracker.transactions().front().txid, QStringLiteral("legacy-tx"));
    QVERIFY(!QFile::exists(legacyPath));

    tracker.setWalletScope(QStringLiteral("bob"));
    QCOMPARE(static_cast<int>(tracker.transactions().size()), 0);

    tracker.setWalletScope(QStringLiteral("alice"));
    tracker.stopPolling();
    QCOMPARE(static_cast<int>(tracker.transactions().size()), 1);
    QCOMPARE(tracker.transactions().front().txid, QStringLiteral("legacy-tx"));
}

void WalletScopedStateTest::advisoryQueueIsolatesPerWalletState() {
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());

    AdvisoryBannerQueue queue(tempDir.path(), nullptr);
    queue.setAutoDisplayEnabled(false);
    queue.setWalletScope(QStringLiteral("alice"));
    queue.enqueue(TerminalAdvisoryEvent{
        QStringLiteral("alice-tx"),
        TxStatus::Evicted,
        QString(),
        QStringLiteral("alice-lineage")
    });

    QCOMPARE(queue.pendingEventCount(), 1);

    queue.setWalletScope(QStringLiteral("bob"));
    QCOMPARE(queue.pendingEventCount(), 0);

    queue.setWalletScope(QStringLiteral("alice"));
    QCOMPARE(queue.pendingEventCount(), 1);
}

void WalletScopedStateTest::advisoryQueueMigratesLegacyStateOnce() {
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());

    QJsonArray events;
    QJsonObject event;
    event["event_id"] = QStringLiteral("legacy-event");
    event["lineage_key"] = QStringLiteral("legacy-lineage");
    event["txid"] = QStringLiteral("legacy-tx");
    event["type"] = static_cast<int>(TxStatus::Failed);
    event["message"] = QStringLiteral("Legacy warning");
    event["created_at"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    events.append(event);

    writeJsonFile(tempDir.path() + QStringLiteral("/advisory_events.json"), QJsonDocument(events));
    writeJsonFile(tempDir.path() + QStringLiteral("/advisory_acknowledged.json"), QJsonDocument(QJsonArray()));

    AdvisoryBannerQueue queue(tempDir.path(), nullptr);
    queue.setAutoDisplayEnabled(false);
    queue.setWalletScope(QStringLiteral("alice"));

    QCOMPARE(queue.pendingEventCount(), 1);
    QVERIFY(!QFile::exists(tempDir.path() + QStringLiteral("/advisory_events.json")));
    QVERIFY(!QFile::exists(tempDir.path() + QStringLiteral("/advisory_acknowledged.json")));

    queue.setWalletScope(QStringLiteral("bob"));
    QCOMPARE(queue.pendingEventCount(), 0);

    queue.setWalletScope(QStringLiteral("alice"));
    QCOMPARE(queue.pendingEventCount(), 1);
}

void WalletScopedStateTest::nonEnglishWalletNamesKeepTheirOwnState() {
    // Wallet names may use any script. Names that differ only in letters
    // outside English must not share tracked transactions.
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    TransactionTracker tracker(tempDir.path(), nullptr);
    const QStringList names = {QStringLiteral("Иван"), QStringLiteral("Петр"), QStringLiteral("山田"),
                               QStringLiteral("田中"), QStringLiteral("Štednja"), QStringLiteral("Žtednja")};
    for (const QString& name : names) {
        tracker.setWalletScope(name);
        tracker.trackSend(makeTrackedTransaction(name + QStringLiteral("-tx")));
        tracker.stopPolling();
    }
    for (const QString& name : names) {
        tracker.setWalletScope(name);
        tracker.stopPolling();
        QCOMPARE(static_cast<int>(tracker.transactions().size()), 1);
        QCOMPARE(tracker.transactions().front().txid, name + QStringLiteral("-tx"));
    }
    // English names keep the file names they always had.
    tracker.setWalletScope(QStringLiteral("My Wallet"));
    tracker.trackSend(makeTrackedTransaction(QStringLiteral("ascii-tx")));
    tracker.stopPolling();
    QVERIFY(QFile::exists(QDir(tempDir.path()).filePath(QStringLiteral("tracked_transactions_My_Wallet.json"))));
}

void WalletScopedStateTest::pendingOperationsBlockARename() {
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    // Settings in a temporary INI file, never the app's own.
    QSettings settings(QDir(tempDir.path()).filePath(QStringLiteral("app.ini")), QSettings::IniFormat);
    const QString data = tempDir.path();
    const QString wallet = QStringLiteral("Štednja");
    QVERIFY(dinero::qt::PendingWalletOperations(settings, data, wallet).isEmpty());

    struct Case { QString key; QString expect; };
    const QList<Case> cases = {
        {QStringLiteral("vault/withdrawalJournal/") + vaultJournalKeyForWalletName(wallet) + QStringLiteral("/stage"),
         QStringLiteral("a vault withdrawal")},
        {QStringLiteral("shielded/transferJournal/") + shieldedSettingsWalletScope(wallet) + QStringLiteral("/stage"),
         QStringLiteral("a private transfer")},
        {QStringLiteral("shielded/operationJournal/") + shieldedSettingsWalletScope(wallet) + QStringLiteral("/shield/stage"),
         QStringLiteral("a shield or unshield")},
        {privateCovenantJournalKey(data, wallet), QStringLiteral("a private covenant operation")},
    };
    for (const Case& c : cases) {
        settings.clear();
        settings.setValue(c.key, QStringLiteral("x"));
        const QStringList pending = dinero::qt::PendingWalletOperations(settings, data, wallet);
        QVERIFY2(pending == QStringList{c.expect}, qPrintable(c.key + QStringLiteral(" -> ") + pending.join(", ")));
        // Another wallet's journal does not block this one.
        QVERIFY(dinero::qt::PendingWalletOperations(settings, data, QStringLiteral("Other")).isEmpty());
    }
}

void WalletScopedStateTest::renameMovesTheAppStateToTheNewName() {
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    QSettings settings(QDir(tempDir.path()).filePath(QStringLiteral("app.ini")), QSettings::IniFormat);
    const QDir data(tempDir.path());
    const QString oldName = QStringLiteral("tednja");
    const QString newName = QStringLiteral("Štednja 貯金");

    const QString oldBook = QStringLiteral("shielded/addressBook/") + shieldedSettingsWalletScope(oldName);
    settings.setValue(oldBook + QStringLiteral("/dshield/entries/1/addr"), QStringLiteral("dshield1abc"));
    settings.setValue(oldBook + QStringLiteral("/dshield/entries/size"), 1);
    // A stale entry an earlier wallet of the new name left is replaced.
    const QString newBook = QStringLiteral("shielded/addressBook/") + shieldedSettingsWalletScope(newName);
    settings.setValue(newBook + QStringLiteral("/dshield/entries/1/addr"), QStringLiteral("stale"));
    // Another wallet's address book is untouched.
    settings.setValue(QStringLiteral("shielded/addressBook/Other/dshield/entries/1/addr"), QStringLiteral("other"));

    const QStringList patterns = {QStringLiteral("tracked_transactions_%1.json"), QStringLiteral("advisory_events_%1.json"),
                                  QStringLiteral("advisory_acknowledged_%1.json")};
    for (const QString& pattern : patterns) {
        QFile f(data.filePath(pattern.arg(walletScopeFileComponent(oldName))));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[\"" + pattern.toUtf8() + "\"]");
    }

    const QStringList failed = dinero::qt::MoveWalletScopedState(settings, data.path(), oldName, newName);
    QVERIFY2(failed.isEmpty(), qPrintable(failed.join(", ")));

    QCOMPARE(settings.value(newBook + QStringLiteral("/dshield/entries/1/addr")).toString(), QStringLiteral("dshield1abc"));
    QCOMPARE(settings.value(newBook + QStringLiteral("/dshield/entries/size")).toInt(), 1);
    settings.beginGroup(oldBook);
    QVERIFY(settings.allKeys().isEmpty());
    settings.endGroup();
    QCOMPARE(settings.value(QStringLiteral("shielded/addressBook/Other/dshield/entries/1/addr")).toString(),
             QStringLiteral("other"));
    for (const QString& pattern : patterns) {
        QVERIFY(!QFile::exists(data.filePath(pattern.arg(walletScopeFileComponent(oldName)))));
        QFile f(data.filePath(pattern.arg(walletScopeFileComponent(newName))));
        QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(pattern));
        QCOMPARE(f.readAll(), QByteArray("[\"" + pattern.toUtf8() + "\"]"));
    }
}

void WalletScopedStateTest::longNonEnglishWalletNamesKeepTheirOwnState() {
    // A 64-character name in Cyrillic or CJK must still get a file it can
    // create (file names are limited to 255 bytes), and two long names that
    // differ only at the end must not share it.
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    TransactionTracker tracker(tempDir.path(), nullptr);
    const QString cyr = QString(QStringLiteral("Ж")).repeated(63);
    const QString cjk = QString(QStringLiteral("貯")).repeated(63);
    const QStringList names = {cyr + QStringLiteral("А"), cyr + QStringLiteral("Б"),
                               cjk + QStringLiteral("一"), cjk + QStringLiteral("二")};
    for (const QString& name : names) {
        tracker.setWalletScope(name);
        tracker.trackSend(makeTrackedTransaction(name.right(1) + QStringLiteral("-tx")));
        tracker.stopPolling();
    }
    for (const QString& name : names) {
        tracker.setWalletScope(name);
        tracker.stopPolling();
        QCOMPARE(static_cast<int>(tracker.transactions().size()), 1);
        QCOMPARE(tracker.transactions().front().txid, name.right(1) + QStringLiteral("-tx"));
    }
    for (const QFileInfo& file : QDir(tempDir.path()).entryInfoList(QDir::Files))
        QVERIFY2(file.fileName().toUtf8().size() <= 255, qPrintable(file.fileName()));
}

QTEST_GUILESS_MAIN(WalletScopedStateTest)

#include "test_wallet_scoped_state.moc"
