// Gates the interface-translation chain for dinero-qt.
//
// It proves the properties the plan depends on, not merely that a file loads:
//   1. A finished translation is applied.
//   2. A marked-but-UNtranslated string falls back to its English source.
//      This is the rule that lets a language ship before it is complete.
//   3. A string that was never marked is returned unchanged.
//   4. The catalog resource path and settings key the app uses are stable.
//
// Checks exit non-zero rather than using assert(), which is a no-op under
// NDEBUG and would silently pass in a Release build.

#include "../src/i18n.h"
#include "../src/apprestart.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QTranslator>
#include <QRegularExpression>
#include <QSettings>
#include <QProcess>
#include <QXmlStreamReader>
#include <QSet>
#include <QTemporaryDir>

#include <cstdio>

namespace {

int g_failures = 0;

void Check(const char* what, bool ok, const QString& detail = QString()) {
  std::printf("  [%s] %s%s%s\n", ok ? "PASS" : "FAIL", what,
              detail.isEmpty() ? "" : " -- ",
              detail.isEmpty() ? "" : detail.toUtf8().constData());
  if (!ok) ++g_failures;
}

void CheckEqual(const char* what, const QString& actual, const QString& expected) {
  const bool ok = (actual == expected);
  Check(what, ok,
        ok ? QString()
           : QStringLiteral("expected \"%1\", got \"%2\"").arg(expected, actual));
}

struct SourceText {
  QByteArray context;
  QByteArray source;
};

// Use the current sources, not another language's potentially outdated catalog.
// lupdate writes only into a private test directory.
QVector<SourceText> ExtractMessages(const QString& tool, const QString& sources,
                                    const QString& output) {
  QProcess scan;
  scan.start(tool, {QStringLiteral("-locations"), QStringLiteral("none"),
                    QStringLiteral("-no-obsolete"), sources, QStringLiteral("-ts"), output});
  if (!scan.waitForFinished(60000) || scan.exitStatus() != QProcess::NormalExit ||
      scan.exitCode() != 0) {
    Check("lupdate succeeds", false, QString::fromUtf8(scan.readAllStandardError()));
    return {};
  }
  QFile file(output);
  if (!file.open(QIODevice::ReadOnly)) {
    Check("source messages readable", false, file.errorString());
    return {};
  }
  QXmlStreamReader xml(&file);
  QVector<SourceText> messages;
  QByteArray context;
  while (!xml.atEnd()) {
    xml.readNext();
    if (!xml.isStartElement()) continue;
    if (xml.name() == QLatin1String("name")) context = xml.readElementText().toUtf8();
    if (xml.name() == QLatin1String("source"))
      messages.push_back({context, xml.readElementText().toUtf8()});
  }
  Check("lupdate produced source messages", !xml.hasError() && !messages.isEmpty(),
        xml.hasError() ? xml.errorString() : QString::number(messages.size()));
  return messages;
}

QStringList Matches(const QString& text, const QRegularExpression& pattern) {
  QStringList values;
  auto it = pattern.globalMatch(text);
  while (it.hasNext()) values << it.next().captured();
  return values;
}

void CheckCatalog(const QString& language, const QTranslator& catalog,
                  const QVector<SourceText>& messages) {
  static const QRegularExpression parameters(QStringLiteral("%(?:L?[0-9]+|n)"));
  // Keep commands, example values and markup intact. Translators may reorder
  // numbered arguments as needed by the target language.
  static const QRegularExpression fixed(QStringLiteral(
      "<(?:pre|code)>[\\s\\S]*?</(?:pre|code)>|<[^>]+>|Label,Address|"
      "abandon ability able about above absent absorb abstract absurd abuse access accident|"
      "abandon\\nability\\nable|--payout-address|una/vB|wallet_registry\\.db|hd_wallet/|wallets/"));
  bool complete = true;
  for (const auto& msg : messages) {
    const auto source = QString::fromUtf8(msg.source);
    const auto value = catalog.translate(msg.context.constData(), msg.source.constData());
    auto expected = Matches(source, parameters);
    auto actual = Matches(value, parameters);
    expected.sort();
    actual.sort();
    if (!value.trimmed().isEmpty() && expected == actual &&
        Matches(source, fixed) == Matches(value, fixed)) continue;
    complete = false;
    Check("message coverage, placeholders and literals", false,
          language + " / " + QString::fromUtf8(msg.context) + " / " + source.left(90));
  }
  Check("catalog matches the current interface", complete, language);
}

}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  QTemporaryDir settingsDirectory;
  if (!settingsDirectory.isValid()) return 2;
  QCoreApplication::setOrganizationName("DineroQtTranslationTest");
  QCoreApplication::setApplicationName("LanguagePicker");
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDirectory.path());

  if (argc != 3 && argc != 5) {
    std::fprintf(stderr, "usage: test_i18n <dinero_de.qm> <dinero_sl.qm> [lupdate src]\n");
    return 2;
  }
  const auto messages = argc == 5
      ? ExtractMessages(app.arguments().at(3), app.arguments().at(4),
                        settingsDirectory.filePath(QStringLiteral("extracted.ts")))
      : QVector<SourceText>{};
  const QString qm_path = QString::fromLocal8Bit(argv[1]);
  if (!QFileInfo::exists(qm_path)) {
    std::fprintf(stderr, "catalog not found: %s\n", qm_path.toUtf8().constData());
    return 2;
  }

  std::printf("== dinero-qt translation chain ==\ncatalog: %s\n",
              qm_path.toUtf8().constData());

  // Settings contract: these two strings are what main.cpp and the Settings
  // picker rely on. Changing them silently would orphan every stored choice.
  std::printf("\n-- contract --\n");
  CheckEqual("settings key is ui/language",
             dinero::qt::i18n::LanguageSettingsKey(), QStringLiteral("ui/language"));
  CheckEqual("source language is English",
             dinero::qt::i18n::SourceLanguageCode(), QStringLiteral("en"));
  CheckEqual("catalog resource path",
             dinero::qt::i18n::CatalogResourcePath(QStringLiteral("de")),
             QStringLiteral(":/i18n/dinero_de.qm"));
  namespace i18n = dinero::qt::i18n;
  Check("flag artwork license is embedded",
        QFile::exists(QStringLiteral(":/language-flags/LICENSE.flag-icons")));
  CheckEqual("first run uses English", i18n::CurrentLanguageCode(), QStringLiteral("en"));
  i18n::SetLanguageCode(QStringLiteral("unavailable"));
  CheckEqual("unknown language falls back to English", i18n::CurrentLanguageCode(), QStringLiteral("en"));
  const auto choices = i18n::AvailableLanguages();
  Check("English is the first choice", !choices.isEmpty() && choices.first().code == "en");
  QSet<QString> required{"en", "es", "zh_CN", "ru", "pt_BR", "de", "fr", "tr", "pl",
                         "ja", "bs", "sl", "sv", "pt_PT", "ms", "id", "bn", "hu", "fi",
                         "da", "nl", "am", "zu", "sw", "ar", "fa", "ur"};
  QSet<QString> seen;
  for (const auto& language : choices) {
    Check("unique language code", !seen.contains(language.code), language.code);
    seen.insert(language.code);
    required.remove(language.code);
    Check("native name and flag available", !language.nativeName.isEmpty() &&
          QFile::exists(language.flagIconPath), language.code);
    const bool rtl = language.code == "ar" || language.code == "fa" || language.code == "ur";
    Check("language layout direction", i18n::TextDirection(language.code) ==
          (rtl ? Qt::RightToLeft : Qt::LeftToRight), language.code);
    i18n::SetLanguageCode(language.code);
    CheckEqual("language choice persists", i18n::CurrentLanguageCode(), language.code);
  }
  Check("all supported languages available", required.isEmpty(), QStringList(required.values()).join(", "));
  i18n::SetLanguageCode(QStringLiteral("en"));
  Check("English needs no translator", !i18n::InstallTranslator(app));

  // The old-snapshot decision appears before the normal app translator is
  // installed. Every offered language must carry the safety-critical choices,
  // not just the language originally used to introduce that dialog.
  const char* legacyDialogSources[] = {
      "Language",
      "This computer has older Dinero data. A new wallet here might miss coins.",
      "Start a separate new wallet",
      "Keep old data for now",
      "I understand this does not move my existing wallets or coins",
      "Dinero could not create a separate data folder. The old data is untouched.",
      "Your wallet files are still in:\n%1\n\n"
      "Do not delete this folder. A wallet with coins from before the current "
      "snapshot needs its full history checked before its balance can be trusted. "
      "Keep your recovery words and ask Dinero support to help recover the existing wallet. "
      "You can reopen the app later to create a separate new wallet.",
  };
  // Exercise shipped QM resources, including contexts used by custom-painted
  // widgets. Exact identifiers and amounts must survive the translation.
  struct Message {
    const char* context;
    const char* source;
    const char* literal = nullptr;
  };
  const Message guidance[] = {
      {"DesktopShell", "Hide wallet data in all Dinero windows"},
      {"DesktopShell", "Unknown command. Enter help to list the local commands.", "help"},
      {"DesktopShell", "The destination and amount are public. Check the full address before sending."},
      {"DesktopShell", "Block candidate found  ·  Acceptance requires node confirmation"},
      {"DesktopShell", "Local hashrate, most recent 90 samples", "90"},
      {"DesktopShell", "Review public payment"},
      {"MiningCinema", "BLOCK CANDIDATE"},
      {"MiningCinema", "Found at height %1"},
      {"MiningCinema", "Matrix Immersive mining display", "Matrix Immersive"},
      {"MainWindow", "Estimated fee  %1 DIN at %2 una/vB\nEstimated total  %3 DIN", "una/vB"},
      {"MainWindow", "The wallet, payment, or fee changed. Review the payment again."},
      {"MainWindow", "Stop the daemon, then back up wallets/, hd_wallet/, and wallet_registry.db from its data directory.", "wallet_registry.db"},
      {"MainWindow", "Confirming (%1/6)"},
      {"RecoveryWordsPolicy", "Show my recovery words"},
      {"RecoveryWordsPolicy", "I have written down these words and my passphrase"},
      {"MainWindow", "The wallet did not record your backup. Please try again."},
      {"WalletWizard", "Step %1 of %2"},
      {"CreateSeedPage", "Retry wallet creation"},
      {"WalletRecovery", "The wallet is still unlocked. Lock it now in Wallet."},
      {"HardwareWalletWidget", "Next signing step"},
      {"OrchardWidget", "An earlier request may still complete on the previous node."},
      {"DpiWidget", "Confirm you were paid"},
      {"PoolPanel", "Acceptance rate unavailable"},
  };
  auto parameters = [](const QString& value) {
    static const QRegularExpression pattern(QStringLiteral("%(?:L?[0-9]+|n)"));
    QStringList found;
    auto matches = pattern.globalMatch(value);
    while (matches.hasNext()) found << matches.next().captured();
    found.sort();
    return found;
  };
  for (const auto& language : dinero::qt::i18n::AvailableLanguages()) {
    if (language.code == dinero::qt::i18n::SourceLanguageCode()) continue;
    QTranslator earlyDialogCatalog;
    Check("offered catalog loads for the old-snapshot dialog",
          earlyDialogCatalog.load(dinero::qt::i18n::CatalogResourcePath(language.code)),
          language.code);
    if (!messages.isEmpty()) CheckCatalog(language.code, earlyDialogCatalog, messages);
    for (const auto& msg : guidance) {
      const auto source = QString::fromUtf8(msg.source);
      const auto localized = earlyDialogCatalog.translate(msg.context, msg.source);
      const auto detail = language.code + " / " + QString::fromLatin1(msg.context) + " / " + source.left(48);
      Check("localized guidance available", !localized.isEmpty() && localized != source, detail);
      Check("dynamic values preserved", parameters(source) == parameters(localized), detail);
      if (msg.literal)
        Check("literal preserved", localized.contains(QString::fromLatin1(msg.literal)), detail);
    }
    // "Send" is also the Danish imperative. The amount and currency are
    // required in all languages, even when the whole heading is identical.
    const auto heading = earlyDialogCatalog.translate("DesktopShell", "Send %1 DIN");
    Check("payment heading includes the amount and unit",
          heading.count("%1") == 1 && heading.count("DIN") == 1, language.code);
    if (i18n::TextDirection(language.code) == Qt::RightToLeft) {
      Check("amount and unit stay together left to right",
            heading.contains(QStringLiteral("\u2066%1 DIN\u2069")), language.code);
    }
    for (const char* source : legacyDialogSources) {
      const QString translated = earlyDialogCatalog.translate("LegacySnapshotDialog", source);
      Check("old-snapshot safety text is translated", !translated.isEmpty(),
            language.code + QStringLiteral(": ") + QString::fromUtf8(source).left(55));
      Check("old-snapshot folder placeholder survives translation",
            translated.count(QStringLiteral("%1")) == QString::fromUtf8(source).count(QStringLiteral("%1")),
            language.code);
    }
  }

  // Before the translator is installed, every string is its English self.
  std::printf("\n-- before install --\n");
  CheckEqual("English source returned when no catalog is installed",
             QCoreApplication::translate("MainWindow", "Settings"),
             QStringLiteral("Settings"));

  QTranslator translator;
  Check("catalog loads", translator.load(qm_path));
  Check("translator installs", QCoreApplication::installTranslator(&translator));

  std::printf("\n-- after install --\n");
  // 1. Finished translations are applied.
  CheckEqual("finished translation is applied (Settings)",
             QCoreApplication::translate("MainWindow", "Settings"),
             QString::fromUtf8("Einstellungen"));
  CheckEqual("finished translation is applied (Show Developer Menu)",
             QCoreApplication::translate("MainWindow", "Show Developer Menu"),
             QString::fromUtf8("Entwicklermen\xC3\xBC anzeigen"));
  CheckEqual("finished translation is applied (Interface language:)",
             QCoreApplication::translate("MainWindow", "Interface language:"),
             QString::fromUtf8("Sprache der Benutzeroberfl\xC3\xA4"
                               "che:"));

  // A string that was never marked is untouched.
  CheckEqual("never-marked string is returned unchanged",
             QCoreApplication::translate("MainWindow",
                                         "this string is not in any catalog"),
             QStringLiteral("this string is not in any catalog"));

  QCoreApplication::removeTranslator(&translator);

  {
    const QString slovenePath = QString::fromLocal8Bit(argv[2]);
    QTranslator slovene;
    Check("Slovenian catalog loads", slovene.load(slovenePath));
    Check("Slovenian translator installs", QCoreApplication::installTranslator(&slovene));
    CheckEqual("Slovenian Settings label",
               QCoreApplication::translate("MainWindow", "Settings"),
               QString::fromUtf8("Nastavitve"));
    CheckEqual("Slovenian wallet setup label",
               QCoreApplication::translate("WelcomePage", "Welcome to Dinero Wallet"),
               QString::fromUtf8("Dobrodošli v denarnici Dinero"));
    CheckEqual("Slovenian label preserves the H/s unit",
               QCoreApplication::translate("MainWindow", "Network: 0 H/s"),
               QString::fromUtf8("Omrežje: 0 H/s"));
    // Template is marked with tr() but intentionally has no Slovenian entry.
    // The English fallback remains visible without changing protocol terms.
    CheckEqual("marked-but-untranslated text falls back to English",
               QCoreApplication::translate("MainWindow", "Template"),
               QStringLiteral("Template"));
    QCoreApplication::removeTranslator(&slovene);
  }

  // ---- restart contract -----------------------------------------------
  // The language picker offers an in-place restart. These properties are what
  // keep it from colliding with the outgoing instance: the replacement must
  // carry the wait flag exactly once and must keep the SAME datadir, or it
  // restarts onto a different wallet or bounces off the single-instance lock.
  std::printf("\n-- restart contract --\n");
  {
    namespace restart = dinero::qt::apprestart;
    const QStringList original{QStringLiteral("/Applications/dinero-qt"),
                               QStringLiteral("-datadir=/tmp/wallet a"),
                               QStringLiteral("--some-flag")};
    const QStringList relaunch = restart::RelaunchArguments(original);

    Check("program path is dropped from the relaunch arguments",
          !relaunch.contains(QStringLiteral("/Applications/dinero-qt")));
    Check("datadir is preserved",
          relaunch.contains(QStringLiteral("-datadir=/tmp/wallet a")));
    Check("other arguments are preserved",
          relaunch.contains(QStringLiteral("--some-flag")));
    CheckEqual("wait flag present exactly once",
               QString::number(relaunch.count(restart::AwaitingRestartFlag())),
               QStringLiteral("1"));
    Check("replacement is detected as awaiting restart",
          restart::StartedAwaitingRestart(relaunch));

    // Restarting twice must not accumulate the flag.
    QStringList second = restart::RelaunchArguments(
        QStringList{QStringLiteral("/Applications/dinero-qt")} + relaunch);
    CheckEqual("flag still appears once after a second restart",
               QString::number(second.count(restart::AwaitingRestartFlag())),
               QStringLiteral("1"));
    Check("a normal start is NOT treated as awaiting restart",
          !restart::StartedAwaitingRestart(
              QStringList{QStringLiteral("/Applications/dinero-qt"),
                          QStringLiteral("-datadir=/tmp/x")}));
    Check("lock wait is long enough for a daemon stop",
          restart::LockWaitMilliseconds() >= 10000);
  }

  std::printf("\n== %s ==\n", g_failures == 0 ? "ALL CHECKS PASSED"
                                              : "FAILURES PRESENT");
  return g_failures == 0 ? 0 : 1;
}
