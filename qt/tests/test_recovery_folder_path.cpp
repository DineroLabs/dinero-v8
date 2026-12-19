#include <QApplication>
#include <QClipboard>
#include <QLabel>
#include <QPushButton>
#include <QTextLayout>
#include <QTimer>
#include <QtTest/QtTest>

#include "legacyrecoveryfolderdialog.h"

class StartupCopyCatalog final : public QTranslator {
public:
    QString translate(const char* context, const char* sourceText, const char*, int) const override {
        if (qstrcmp(context, "MainWindow") == 0 && qstrcmp(sourceText, "Copy") == 0)
            return QStringLiteral("نسخ");
        return {};
    }
};

class RecoveryFolderPathTest : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void copyUsesTheStartupCatalogWithoutInstallingItGlobally() {
        const StartupCopyCatalog catalog;
        // Startup has not installed an application translator yet.
        QCOMPARE(QCoreApplication::translate("MainWindow", "Copy"), QStringLiteral("Copy"));
        const QString path = QStringLiteral("/demo/wallet-01");
        dinero::qt::RtlRecoveryFolderDialog localized(QStringLiteral("Recovery"), QStringLiteral("%1"),
                                                       path, QLatin1Char('/'), catalog);
        const auto* copy = localized.findChild<QPushButton*>(QStringLiteral("copyLegacyRecoveryFolder"));
        QVERIFY(copy);
        QCOMPARE(copy->text(), QStringLiteral("نسخ"));

        const QTranslator emptyCatalog;
        dinero::qt::RtlRecoveryFolderDialog fallback(QStringLiteral("Recovery"), QStringLiteral("%1"),
                                                      path, QLatin1Char('/'), emptyCatalog);
        const auto* fallbackCopy = fallback.findChild<QPushButton*>(QStringLiteral("copyLegacyRecoveryFolder"));
        QVERIFY(fallbackCopy);
        QCOMPARE(fallbackCopy->text(), QStringLiteral("Copy"));
    }

    void leftToRightRetainsTheExistingMessageBox() {
        const QString path = QStringLiteral("/demo/wallet-01");
        const QString message = QStringLiteral("Wallet folder:\n%1");
        QString seen;
        QTimer::singleShot(0, [&] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box) {
                seen = box->text();
                box->accept();
            } else if (auto* other = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                other->reject();
            }
        });
        const QTranslator catalog;
        dinero::qt::showLegacyRecoveryFolder(QStringLiteral("Recovery"), message, path, Qt::LeftToRight, catalog);
        QCOMPARE(seen, message.arg(QDir::toNativeSeparators(path)));
    }

    void controlCharactersAreShownAsFourHexDigits() {
        const auto path = QStringLiteral("/demo/") + QChar(0x202e) + QStringLiteral("wallet\n");
        const auto visible = dinero::qt::rtlRecoveryFolderForDisplay(path, QChar('/'));
        QVERIFY(visible.contains(QStringLiteral("\\u202ewallet\\u000a")));
        QVERIFY(!visible.contains(QChar(0x202e)));
        QVERIFY(!visible.contains(QChar('\n')));
    }

    void visualOrderAndCopy_data() {
        QTest::addColumn<QString>("path");
        QTest::addColumn<QChar>("separator");
        QTest::addColumn<QString>("description");
        const QString arabic = QStringLiteral("لا تزال ملفات محفظتك في:\n%1\n\nلا تحذف هذا المجلد.");
        const QString persian = QStringLiteral("فایل‌های کیف پولتان هنوز در این مسیر هستند:\n%1");
        const QString urdu = QStringLiteral("آپ کی والیٹ فائلیں اب بھی یہاں ہیں:\n%1");
        const auto posix = QStringLiteral("/srv/محافظ/نسخة/2026/wallet-01");
        QTest::newRow("arabic") << posix << QChar('/') << arabic;
        QTest::newRow("persian") << posix << QChar('/') << persian;
        QTest::newRow("urdu") << posix << QChar('/') << urdu;
        QTest::newRow("windows-drive") << QStringLiteral("C:\\محافظ\\نسخة\\2026\\wallet-01")
                                        << QChar('\\') << arabic;
        QTest::newRow("windows-unc") << QStringLiteral("\\\\server\\share\\محافظ\\نسخة\\2026\\wallet-01\\")
                                      << QChar('\\') << persian;
    }

    void visualOrderAndCopy() {
        QFETCH(QString, path);
        QFETCH(QChar, separator);
        QFETCH(QString, description);
        const QTranslator catalog;
        dinero::qt::RtlRecoveryFolderDialog dialog(QStringLiteral("Recovery"), description, path, separator, catalog);
        dialog.show();
        QCoreApplication::processEvents();

        const auto* label = dialog.findChild<QLabel*>(QStringLiteral("legacyRecoveryFolderDescription"));
        QVERIFY(label);
        QCOMPARE(label->textFormat(), Qt::PlainText);
        const QString pathLine = label->text().section(QLatin1Char('\n'), 1, 1);
        QTextLayout layout(pathLine, label->font());
        QTextOption option;
        option.setTextDirection(label->layoutDirection());
        layout.setTextOption(option);
        layout.beginLayout();
        auto line = layout.createLine();
        QVERIFY(line.isValid());
        line.setLineWidth(4096);
        layout.endLayout();

        // Inspect glyph positions through Qt's own text layout engine, not just
        // the QString (which is still in logical order even with the old bug).
        const auto centerX = [&](const QString& name) {
            const int first = pathLine.indexOf(name);
            return line.cursorToX(first + 1);
        };
        const QString firstRtl = QStringLiteral("محافظ");
        const QString secondRtl = QStringLiteral("نسخة");
        const QString number = QStringLiteral("2026");
        const QString last = QStringLiteral("wallet-01");
        QVERIFY(pathLine.contains(firstRtl) && pathLine.contains(secondRtl)
                && pathLine.contains(number) && pathLine.contains(last));
        QVERIFY(centerX(firstRtl) < centerX(secondRtl));
        QVERIFY(centerX(secondRtl) < centerX(number));
        QVERIFY(centerX(number) < centerX(last));

        auto* copy = dialog.findChild<QPushButton*>(QStringLiteral("copyLegacyRecoveryFolder"));
        QVERIFY(copy);
        QTest::mouseClick(copy, Qt::LeftButton);
        QCOMPARE(QApplication::clipboard()->text(), path);
        QVERIFY(dialog.isVisible());
        QApplication::clipboard()->clear();
        QTest::keySequence(&dialog, QKeySequence::Copy);
        QCOMPARE(QApplication::clipboard()->text(), path);
    }
};

QTEST_MAIN(RecoveryFolderPathTest)
#include "test_recovery_folder_path.moc"
