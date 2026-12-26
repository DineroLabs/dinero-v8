#include <QtTest/QtTest>
#include <QCryptographicHash>

#include "../src/walletnameutils.h"

#include <QJsonObject>

class WalletNameUtilsTest : public QObject {
  Q_OBJECT

private Q_SLOTS:
  void normalizeCollapsesWhitespaceAndInvalidChars();
  void normalizeAvoidsWindowsReservedNames();
  void validateRejectsEmptyOrTooLongNames();
  void restoreNameUnique();
  void restoreNameIsValid();
  void restoreErrorClassify();
  void rollbackOnlyWhatMightExist();
  void restoreConfirmationSaysPhraseRestoresP2mr();
  void restoreWarnsWhenP2mrNotRecovered();
  void restoreWarnsWhenRescanFailed();
  void restoreRecoveryNoticePerState();
  void walletScopeFileComponentIsUnchanged();
};

void WalletNameUtilsTest::normalizeCollapsesWhitespaceAndInvalidChars() {
  QCOMPARE(normalizeWalletName(QStringLiteral("  Savings   Wallet  ")),
           QStringLiteral("Savings Wallet"));
  QCOMPARE(normalizeWalletName(QStringLiteral("family/work!2026")),
           QStringLiteral("familywork2026"));
  QCOMPARE(normalizeWalletName(QStringLiteral("Alpha_Beta-01")),
           QStringLiteral("Alpha_Beta-01"));
}

void WalletNameUtilsTest::normalizeAvoidsWindowsReservedNames() {
  QCOMPARE(normalizeWalletName(QStringLiteral("CON")), QStringLiteral("CON_"));
  QCOMPARE(normalizeWalletName(QStringLiteral("lpt1")), QStringLiteral("lpt1_"));
}

void WalletNameUtilsTest::validateRejectsEmptyOrTooLongNames() {
  QString normalized;
  QVERIFY(!validateWalletNameInput(QStringLiteral("   "), &normalized).isEmpty());
  QCOMPARE(normalized, QString());

  const QString longName(65, QChar('a'));
  QVERIFY(validateWalletNameInput(longName, &normalized).contains(QStringLiteral("64")));
  QCOMPARE(normalized.size(), 65);

  QVERIFY(validateWalletNameInput(QStringLiteral("wallet 01"), &normalized).isEmpty());
  QCOMPARE(normalized, QStringLiteral("wallet 01"));
}

void WalletNameUtilsTest::restoreNameUnique() {
  QCOMPARE(uniqueRestoreName(QStringLiteral("Main"), {}), QStringLiteral("Main"));
  QCOMPARE(uniqueRestoreName(QStringLiteral("Main"), {QStringLiteral("main")}), QStringLiteral("Main restored"));
  QCOMPARE(uniqueRestoreName(QStringLiteral("Main"), {QStringLiteral("Main"), QStringLiteral("Main restored")}),
           QStringLiteral("Main restored 2"));
  QCOMPARE(uniqueRestoreName(QStringLiteral("  Main  "), {QStringLiteral("Main")}), QStringLiteral("Main restored"));
}

void WalletNameUtilsTest::restoreNameIsValid() {
  const QString suggested = uniqueRestoreName(QStringLiteral("Savings"), {QStringLiteral("Savings")});
  QString normalized;
  QVERIFY(validateWalletNameInput(suggested, &normalized).isEmpty());
  QCOMPARE(normalized, suggested);
  const QString longBase(64, QChar('a'));
  const QString suggestedLong = uniqueRestoreName(longBase, {longBase});
  QVERIFY(validateWalletNameInput(suggestedLong).isEmpty());
}

void WalletNameUtilsTest::restoreErrorClassify() {
  QCOMPARE(classifyRestoreError(QStringLiteral("Wallet already exists: Main. Restore under a new wallet name; existing wallets cannot be overwritten.")),
           RestoreErrorKind::NameExists);
  QCOMPARE(classifyRestoreError(QStringLiteral("Invalid BIP39 mnemonic (checksum failed)")), RestoreErrorKind::Other);
  QCOMPARE(classifyRestoreError(QString()), RestoreErrorKind::None);
  // The node's own words (methods_wallet_context.cpp). Without the snapshot
  // reason the same refusal can come from a busy node that has every block.
  const QString refused = QStringLiteral("Snapshot-aware wallet recovery is required; existing wallet was not changed");
  QCOMPARE(classifyRestoreError(refused + QStringLiteral(". This node was started from a snapshot and does not have the older "
               "blocks that show this wallet's coins. The coins are safe. Restore the words on a node that was synced from "
               "the first block.")), RestoreErrorKind::NeedsFullHistory);
  QCOMPARE(classifyRestoreError(refused), RestoreErrorKind::Other);
  QVERIFY(restoreNeedsFullHistoryText().contains(QStringLiteral("Nothing was changed")));
  QVERIFY(restoreNeedsFullHistoryText().contains(QStringLiteral("coins are safe")));
  // Recorded from a PR #813 daemon: same name with different capitals collides on
  // case-insensitive disks and surfaces as a file error.
  QCOMPARE(classifyRestoreError(QStringLiteral("Wallet restoration failed: Wallet database file already exists: /data/wallets/wallet_PROBE.db")),
           RestoreErrorKind::NameExists);
}

void WalletNameUtilsTest::restoreConfirmationSaysPhraseRestoresP2mr() {
  const QString text = restoreConfirmationText(QStringLiteral("Main"));
  QVERIFY(text.contains(QStringLiteral("'Main'")));
  QVERIFY(text.contains(QStringLiteral("restores your Taproot and P2MR addresses")));
  // The restore keeps looking past the first 20 P2MR addresses (a moving
  // gap limit): the old "create addresses up to them" advice is gone.
  QVERIFY(text.contains(QStringLiteral("20 unused in a row")));
  QVERIFY(!text.contains(QStringLiteral("first 20 P2MR addresses")));
  QVERIFY(!text.contains(QStringLiteral("receive addresses up to")));
  // The phrase restores P2MR now: the old advice must not come back.
  QVERIFY(!text.contains(QStringLiteral("does not recover"), Qt::CaseInsensitive));
  QVERIFY(!text.contains(QStringLiteral("full wallet backup"), Qt::CaseInsensitive));
}

void WalletNameUtilsTest::restoreWarnsWhenP2mrNotRecovered() {
  // A complete restore carries no p2mr_error: no warning.
  QVERIFY(restoreReplyWarning(QStringLiteral("Main"),
                             QJsonObject{{QStringLiteral("success"), true},
                                         {QStringLiteral("p2mr_addresses_recovered"), 20}}).isEmpty());
  // A string error is shown with what to do next.
  const QString warning = restoreReplyWarning(QStringLiteral("Main"),
      QJsonObject{{QStringLiteral("success"), true},
                  {QStringLiteral("p2mr_error"), QStringLiteral("v7_master_key_not_loaded")}});
  QVERIFY(warning.contains(QStringLiteral("'Main'")));
  QVERIFY(warning.contains(QStringLiteral("v7_master_key_not_loaded")));
  QVERIFY(warning.contains(QStringLiteral("Rescan Wallet")));
  QVERIFY(!warning.contains(QStringLiteral("receive addresses up to")));
  QVERIFY(!warning.contains(QStringLiteral("still unlocked")));
  // The daemon passes on the address handler's error, which can be an object.
  const QString fromObject = restoreReplyWarning(QStringLiteral("Main"),
      QJsonObject{{QStringLiteral("p2mr_error"),
                   QJsonObject{{QStringLiteral("code"), -4}, {QStringLiteral("message"), QStringLiteral("store busy")}}}});
  QVERIFY(!fromObject.isEmpty());
  QVERIFY(fromObject.contains(QStringLiteral("store busy")));
  // A failed relock leaves the wallet open: the daemon says so with a flag,
  // whatever the error's wording.
  QVERIFY(restoreReplyWarning(QStringLiteral("Main"),
      QJsonObject{{QStringLiteral("p2mr_error"), QStringLiteral("lock failed")},
                  {QStringLiteral("wallet_left_unlocked"), true}})
              .contains(QStringLiteral("still unlocked")));
  // Without the flag no wording asks for it, not even "locked again".
  QVERIFY(!restoreReplyWarning(QStringLiteral("Main"),
      QJsonObject{{QStringLiteral("p2mr_error"),
                   QStringLiteral("the wallet could not be locked again after recovering P2MR addresses")}})
              .contains(QStringLiteral("still unlocked")));
}

void WalletNameUtilsTest::restoreWarnsWhenRescanFailed() {
  QVERIFY(restoreReplyWarning(QStringLiteral("Main"),
                              QJsonObject{{QStringLiteral("success"), true},
                                          {QStringLiteral("rescan_success"), true}}).isEmpty());
  const QString warning = restoreReplyWarning(QStringLiteral("Main"),
      QJsonObject{{QStringLiteral("success"), true}, {QStringLiteral("rescan_success"), false},
                  {QStringLiteral("rescan_error"), QStringLiteral("index unavailable")}});
  QVERIFY(warning.contains(QStringLiteral("chain rescan failed")));
  QVERIFY(warning.contains(QStringLiteral("index unavailable")));
  QVERIFY(warning.contains(QStringLiteral("Rescan Wallet")));
}

void WalletNameUtilsTest::restoreRecoveryNoticePerState() {
  auto info = [](const QString& state, const QString& detail = QString(), bool p2mrUnavailable = false) {
    QJsonObject recovery{{QStringLiteral("route"), QStringLiteral("rescan")}, {QStringLiteral("state"), state}};
    if (!detail.isEmpty()) recovery.insert(QStringLiteral("detail"), detail);
    if (p2mrUnavailable) recovery.insert(QStringLiteral("p2mr_unavailable"), true);
    return QJsonObject{{QStringLiteral("restore_recovery"), recovery}};
  };
  // No restore status: nothing shown.
  QVERIFY(restoreRecoveryNotice(QJsonObject{{QStringLiteral("walletname"), QStringLiteral("Main")}}).text.isEmpty());

  const auto complete = restoreRecoveryNotice(info(QStringLiteral("complete")));
  QVERIFY(complete.complete && !complete.warning);
  QVERIFY(complete.text.contains(QStringLiteral("20 unused in a row")));
  QVERIFY(!complete.text.contains(QStringLiteral("first 20 P2MR addresses")));

  const auto waiting = restoreRecoveryNotice(info(QStringLiteral("waiting_for_unlock")));
  QVERIFY(waiting.warning && !waiting.complete);
  QVERIFY(waiting.text.contains(QStringLiteral("unlock this wallet")));

  const auto running = restoreRecoveryNotice(info(QStringLiteral("in_progress")));
  QVERIFY(!running.warning && !running.complete && running.text.contains(QStringLiteral("in progress")));

  const auto interrupted = restoreRecoveryNotice(info(QStringLiteral("interrupted")));
  QVERIFY(interrupted.warning && interrupted.text.contains(QStringLiteral("Rescan Wallet")));

  const auto incomplete = restoreRecoveryNotice(info(QStringLiteral("incomplete"), QStringLiteral("the chain rescan failed")));
  QVERIFY(incomplete.warning && !incomplete.complete);
  QVERIFY(incomplete.text.contains(QStringLiteral("the chain rescan failed")));
  QVERIFY(incomplete.text.contains(QStringLiteral("Rescan Wallet")));
  QVERIFY(!incomplete.text.contains(QStringLiteral("receive addresses up to")));

  // Without a P2MR master of its own a rescan cannot help: point to the backup.
  const auto noMaster = restoreRecoveryNotice(info(QStringLiteral("incomplete"), QStringLiteral("x"), true));
  QVERIFY(noMaster.warning && noMaster.text.contains(QStringLiteral("wallet backup")));
  QVERIFY(!noMaster.text.contains(QStringLiteral("Rescan Wallet")));
  // The cause is not known to be keys sealed under another master.
  QVERIFY(noMaster.text.contains(QStringLiteral("no P2MR master")));
  QVERIFY(!noMaster.text.contains(QStringLiteral("sealed under another master")));

  // One "seen" key per wallet, apart for names in other scripts.
  QVERIFY(restoreCompleteSeenKey(QStringLiteral("Иван")) != restoreCompleteSeenKey(QStringLiteral("Петр")));
  QVERIFY(restoreCompleteSeenKey(QStringLiteral("Main")).startsWith(QStringLiteral("restoreRecovery/completeSeen/")));
}

void WalletNameUtilsTest::rollbackOnlyWhatMightExist() {
  // A node error does not prove ownership of the requested name. It may be
  // the user's existing wallet, so cancellation must preserve it.
  QVERIFY(!keepRollbackCandidateAfterRpc(/*daemonResponded=*/true, /*success=*/false));
  // No answer (timeout): ownership is unknown, so preserve any wallet with
  // this name instead of deleting an existing one during wizard cleanup.
  QVERIFY(!keepRollbackCandidateAfterRpc(false, false));
  // Success: the provisional wallet is ours to roll back on cancel.
  QVERIFY(keepRollbackCandidateAfterRpc(true, true));
}

// The per-wallet file name component the transaction tracker and the
// advisory banner each had a copy of: one shared function now, giving the
// same bytes, so existing wallets keep their banner and tracker files.
void WalletNameUtilsTest::walletScopeFileComponentIsUnchanged() {
  QCOMPARE(walletScopeFileComponent(QStringLiteral("My Wallet")), QStringLiteral("My_Wallet"));
  QCOMPARE(walletScopeFileComponent(QStringLiteral("  Main ")), QStringLiteral("Main"));
  QCOMPARE(walletScopeFileComponent(QStringLiteral("a/b:c")), QStringLiteral("a_b_c"));
  QCOMPARE(walletScopeFileComponent(QString::fromUtf8("\xC5\xA0tednja")), QStringLiteral(".u160.tednja"));
  QCOMPARE(walletScopeFileComponent(QString::fromUtf8("\xE5\xB1\xB1\xE7\x94\xB0")), QStringLiteral(".u5c71..u7530."));
  QVERIFY(walletScopeFileComponent(QStringLiteral("   ")).isEmpty());
  QString longName;
  for (int i = 0; i < 70; ++i) longName += QString::fromUtf8("\xE5\xB1\xB1");
  QString encoded;
  for (int i = 0; i < 70; ++i) encoded += QStringLiteral(".u5c71.");
  const QString digest = QString::fromLatin1(
      QCryptographicHash::hash(encoded.toUtf8(), QCryptographicHash::Sha256).toHex().left(16));
  QCOMPARE(walletScopeFileComponent(longName), encoded.left(183) + QLatin1Char('-') + digest);
}

QTEST_GUILESS_MAIN(WalletNameUtilsTest)

#include "test_wallet_name_utils.moc"
