// Exercise the production Qt startup path with private settings and no GUI.
// With --fixture the caller owns the temporary test directory and supplies
// a real dinerod. Only its offline maintenance commands may be invoked.
#include "walletstartup.h"
#include "walletrecoverypending.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>

#include <cstdio>
#include <stdexcept>

using namespace dinero::qt;
namespace {
using History = WalletFolderStatus::History;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void write(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "fixture write");
}

void tests() {
    check(!ParseWalletFolderStatus("log\nlegacy_snapshot_status=legacy_empty\n"), "no inventory");
    check(!ParseWalletFolderStatus("wallet_material=present\nlegacy_snapshot_status=legacy_empty\n"), "conflict");
    check(!ParseWalletFolderStatus("wallet_material=empty\nwallet_material=empty\nlegacy_snapshot_status=missing"), "duplicate");
    check(!ParseWalletFolderStatus("wallet_material=empty\nlegacy_snapshot_status=newer"), "unknown");
    const auto old = ParseWalletFolderStatus("log\r\nwallet_material=present\r\nlegacy_snapshot_status=legacy_wallets\r\n");
    check(old && old->history == History::Legacy && old->hasWallets, "Windows status");
    const auto rebuild = ParseWalletFolderStatus(
        "wallet_material=present\r\nlegacy_snapshot_status=shielded_history_rebuild\r\n");
    check(rebuild && rebuild->history == History::ShieldedRebuild && rebuild->hasWallets, "shielded rebuild");
    check(!ParseWalletFolderStatus("wallet_material=empty\nlegacy_snapshot_status=shielded_history_rebuild"),
          "a history rebuild cannot select an empty wallet");
    QTemporaryDir root;
    check(root.isValid(), "temp folder");
    const auto original = root.filePath("Dinero");
    check(QDir().mkdir(original), "original folder");
    QSettings prefs(root.filePath("prefs.ini"), QSettings::IniFormat);
    const auto noCopy = [](const QString&, const QString&) -> WalletStartup {
        throw std::runtime_error("unexpected copy");
    };
    auto run = [&](History kind, bool material) {
        return SelectDesktopWallet(prefs, original, [=](const QString&) {
            return WalletFolderStatus{kind, material};
        }, noCopy);
    };
    check(run(History::Missing, false).directory == original, "fresh");
    check(run(History::CurrentOrFull, true).directory == original, "working wallets");
    check(SelectDesktopWallet(prefs, original, [](const QString&) {
        return std::optional<WalletFolderStatus>{};
    }, noCopy).directory.isEmpty(), "failed probe must stop");
    const auto fresh = run(History::Legacy, false);
    check(fresh.directory != original && QFileInfo(fresh.directory).isDir(), "empty old snapshot");
    check(run(History::Legacy, false).directory == fresh.directory, "reuse, no duplicate");
    prefs.setValue(kActiveDirAfterLegacySnapshotKey, root.filePath("gone"));
    check(run(History::Legacy, true).directory.isEmpty(), "missing selected profile");
    prefs.clear();

    const auto target = root.filePath("Recovery");
    AdoptWalletsStatus report;
    report.result = AdoptWalletsResult::Ready;
    report.wallets.push_back({"9", true, false, 3000, "Oscar"});
    report.requiredFreeBytes = 100;
    report.targetFreeBytes = 99;
    auto copy = [&](bool copying) {
        check(!copying, "unexpected write");
        return report;
    };
    check(CopyDesktopWallets(prefs, original, target, copy).directory.isEmpty(), "no space");
    check(!prefs.contains(kPendingWalletRecoveryKey), "must not start when full");
    report.targetFreeBytes = 101;
    const auto stopped = CopyDesktopWallets(prefs, original, target,
        [&](bool copying) -> std::optional<AdoptWalletsStatus> {
            if (!copying) return report;
            check(prefs.value(kPendingWalletRecoveryKey).toString() == target, "write ahead");
            return std::nullopt;
        });
    check(stopped.directory.isEmpty() && !prefs.contains(kActiveDirAfterLegacySnapshotKey), "interrupted");
    report.result = AdoptWalletsResult::AlreadyAdopted;
    report.recoveryTarget = true;
    check(CopyDesktopWallets(prefs, original, target, copy).directory.isEmpty(), "no marker");
    check(QDir().mkdir(target), "fixture destination");
    const QString file = QDir(target).filePath(kWalletRecoveryTargetMarker);
    write(file, "state=complete\nsource=" + original.toUtf8() + "\n");
    check(CopyDesktopWallets(prefs, original, target, copy).directory.isEmpty(), "no registry");
    write(QDir(target).filePath("wallet_registry.db"), "test");
    write(file, "state=complete\nsource=" + fresh.directory.toUtf8() + "\n");
    check(CopyDesktopWallets(prefs, original, target, copy).directory.isEmpty(), "wrong source");
    write(file, "state=unfinished\nsource=" + original.toUtf8() + "\n");
    check(CopyDesktopWallets(prefs, original, target, copy).directory.isEmpty(), "incomplete");
    write(file, "state=complete\nsource=" + original.toUtf8() + "\n");
    check(CopyDesktopWallets(prefs, original, target, copy).directory == target, "verified retry");
    report.result = AdoptWalletsResult::Ready;
    const auto changed = CopyDesktopWallets(prefs, original, target, [&](bool copying) {
        auto r = report;
        if (copying) {
            r.result = AdoptWalletsResult::Adopted;
            r.wallets[0].id = "17";
        }
        return r;
    });
    check(changed.problem == "source_changed" && changed.directory.isEmpty(), "wallet changed");
}

int live(const QString& daemon, const QString& base, const QString& mode) {
    QDir root(base);
    check(root.exists("fixture-only"), "expected disposable fixture");
    QSettings prefs(root.filePath("prefs.ini"), QSettings::IniFormat);
    const auto original = root.filePath("Dinero");
    if (mode == "newer") prefs.setValue(kActiveDirAfterLegacySnapshotKey, root.filePath("Dinero-current-1"));
    if (mode == "older") prefs.setValue(kUsePreservedLegacyDirKey, true);
    if (mode == "resume") RememberPendingWalletRecovery(prefs, root.filePath("unfinished"));
    int writes = 0;
    auto run = [&](const QStringList& args) {
        QProcess child;
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(daemon, args);
        check(child.waitForStarted() && child.waitForFinished(60000), "offline command timeout");
        check(child.exitStatus() == QProcess::NormalExit, "offline command crashed");
        return std::make_pair(child.exitCode(), child.readAllStandardOutput());
    };
    const auto result = SelectDesktopWallet(prefs, original, [&](const QString& dir) {
        auto [code, text] = run({"--legacy-snapshot-status", "--datadir", dir});
        return code == 0 ? ParseWalletFolderStatus(QString::fromUtf8(text)) : std::nullopt;
    }, [&](const QString& source, const QString& target) {
        if (mode == "funded") {
            // The isolated Orchard regtest fixture binds its PoW profile
            // while the directory is empty, before the desktop copies files.
            check(root.rename("bound-profile", target), "could not prepare fresh regtest target");
        }
        return CopyDesktopWallets(prefs, source, target, [&](bool copying) {
            if (copying) ++writes;
            auto [code, text] = run({copying ? "--adopt-wallets" : "--adopt-wallets-status",
                                     "--from", source, "--datadir", target});
            const auto report = ParseAdoptWalletsStatus(text.toStdString());
            check(report && code == (report->result == AdoptWalletsResult::Refused ? 1 : 0), "bad report");
            return report;
        });
    });
    const auto json = QJsonDocument(QJsonObject{
        {"directory", result.directory}, {"problem", result.problem}, {"writes", writes},
        {"pending", prefs.contains(kPendingWalletRecoveryKey)},
        {"earlier", prefs.value(kRecoveredWalletDirKey).toString()},
        {"active", prefs.value(kActiveDirAfterLegacySnapshotKey).toString()}
    }).toJson(QJsonDocument::Compact);
    std::puts(json.constData());
    return 0;
}
} // namespace

int main(int argc, char** argv) try {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() == 5 && args[1] == "--fixture") return live(args[2], args[3], args[4]);
    check(args.size() == 1, "unexpected arguments");
    tests();
    std::puts("Automatic desktop wallet selection and interruption checks passed");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
