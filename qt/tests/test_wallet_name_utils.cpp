#include <QtTest/QtTest>
#include <QCryptographicHash>

#include "../src/walletnameutils.h"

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
  // Recorded from a PR #813 daemon: same name with different capitals collides on
  // case-insensitive disks and surfaces as a file error.
  QCOMPARE(classifyRestoreError(QStringLiteral("Wallet restoration failed: Wallet database file already exists: /data/wallets/wallet_PROBE.db")),
           RestoreErrorKind::NameExists);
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
