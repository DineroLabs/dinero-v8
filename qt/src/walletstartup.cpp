#include "walletstartup.h"
#include "walletrecoverypending.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

namespace dinero::qt {
namespace {

bool SameFolder(const QString& a, const QString& b) {
    return !a.isEmpty() && !b.isEmpty() && QFileInfo(a).isDir() && QFileInfo(a) == QFileInfo(b);
}

bool CompleteCopy(const QString& target, const QString& source) {
    const auto marker = ReadWalletRecoveryMarker(target);
    const QFileInfo registry(QDir(target).filePath(QStringLiteral("wallet_registry.db")));
    return marker && marker->state == RecoveryMarkerState::Complete &&
           SameFolder(QString::fromStdString(marker->source), source) &&
           registry.isFile() && !registry.isSymbolicLink() && registry.size() > 0;
}

} // namespace

QString NewDesktopWalletFolder(const QString& directory, const QString& prefix) {
    const QDir parent(directory);
    const auto stem = prefix + QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    for (int i = 0; i < 100; ++i) {
        const QFileInfo path(parent.filePath(i == 0 ? stem : stem + QStringLiteral("-%1").arg(i)));
        if (!path.exists() && !path.isSymbolicLink()) return path.absoluteFilePath();
    }
    return {};
}

std::optional<WalletFolderStatus> ParseWalletFolderStatus(const QString& output) {
    using History = WalletFolderStatus::History;
    QString kind, material;
    for (const auto& raw : output.split('\n')) {
        const auto line = raw.trimmed();
        if (line.startsWith("legacy_snapshot_status=")) {
            if (!kind.isNull()) return std::nullopt;
            kind = line.section('=', 1);
        } else if (line.startsWith("wallet_material=")) {
            if (!material.isNull()) return std::nullopt;
            material = line.section('=', 1);
        }
    }
    if (material != "present" && material != "empty") return std::nullopt;
    const bool wallets = material == "present";
    if (kind == "current_or_full") return WalletFolderStatus{History::CurrentOrFull, wallets};
    if (kind == "missing") return WalletFolderStatus{History::Missing, wallets};
    if (kind == "shielded_history_rebuild" && wallets)
        return WalletFolderStatus{History::ShieldedRebuild, true};
    if (kind == (wallets ? "legacy_wallets" : "legacy_empty"))
        return WalletFolderStatus{History::Legacy, wallets};
    return std::nullopt;
}

std::optional<RecoveryMarker> ReadWalletRecoveryMarker(const QString& folder) {
    QFile file(QDir(folder).filePath(QString::fromLatin1(kWalletRecoveryTargetMarker)));
    const QFileInfo info(file);
    if (!info.exists() && !info.isSymbolicLink()) return std::nullopt;
    if (!info.isFile() || info.isSymbolicLink() || !file.open(QIODevice::ReadOnly))
        return RecoveryMarker{};
    const auto contents = file.read(64 * 1024);
    if (!file.atEnd() || file.error() != QFile::NoError) return RecoveryMarker{};
    return ParseRecoveryMarker(std::string_view(contents.constData(), size_t(contents.size())));
}

QString SelectNewFullHistoryFolder(QSettings& settings, const QString& original, quint64 freeBytes) {
    const auto selected = settings.value(kActiveDirAfterLegacySnapshotKey);
    const auto useOld = settings.value(kUsePreservedLegacyDirKey);
    if (settings.status() != QSettings::NoError) return "settings_failed";
    // Two wallet folders are already in use, and one of them has every block.
    if (!settings.value(kRecoveredWalletDirKey).toString().isEmpty()) return "already_recovered";
    if (freeBytes < kFullHistoryFolderBytes) return "target_insufficient_space";
    const auto source = QFileInfo(original).absoluteFilePath();
    const auto folder = NewDesktopWalletFolder(QFileInfo(original).absolutePath(), QStringLiteral("Dinero-full-history-"));
    if (folder.isEmpty() || source.contains('\n') || !QDir().mkdir(folder)) return "target_not_writable";
    QSaveFile marker(QDir(folder).filePath(QString::fromLatin1(kWalletRecoveryTargetMarker)));
    const auto contents = "wallet_recovery_target_version=1\nstate=complete\nsource=" + source.toUtf8() + "\nwallets=0\n";
    if (!marker.open(QIODevice::WriteOnly) || marker.write(contents) != contents.size() || !marker.commit()) {
        QDir().rmdir(folder);
        return "target_not_writable";
    }
    settings.setValue(kActiveDirAfterLegacySnapshotKey, folder);
    settings.setValue(kUsePreservedLegacyDirKey, false);
    settings.sync();
    if (settings.status() == QSettings::NoError) return {};
    selected.isValid() ? settings.setValue(kActiveDirAfterLegacySnapshotKey, selected)
                       : settings.remove(kActiveDirAfterLegacySnapshotKey);
    useOld.isValid() ? settings.setValue(kUsePreservedLegacyDirKey, useOld)
                     : settings.remove(kUsePreservedLegacyDirKey);
    settings.sync();
    QFile::remove(marker.fileName());
    QDir().rmdir(folder);
    return "settings_failed";
}

WalletStartup CopyDesktopWallets(QSettings& settings, const QString& source, const QString& target,
                                 const AdoptWalletsCommand& command) {
    const auto preview = command(false);
    if (!preview) return {{}, "no_status"};
    auto refused = [](const AdoptWalletsStatus& report) -> WalletStartup {
        return {{}, QString::fromStdString(report.reason), QString::fromStdString(report.detail)};
    };
    if (preview->result == AdoptWalletsResult::Refused) return refused(*preview);
    if (preview->wallets.empty()) return {{}, "source_no_wallets"};
    bool leftBehind = OldFolderStillHoldsData(*preview);
    if (preview->result == AdoptWalletsResult::Ready) {
        if (NextRecoveryStep(*preview) != RecoveryNextStep::Proceed)
            return {{}, "target_insufficient_space"};
        RememberPendingWalletRecovery(settings, target);
        if (settings.status() != QSettings::NoError) return {{}, "settings_failed", target};
        const auto copied = command(true);
        if (!copied) return {{}, "copy_failed"};
        if (copied->result == AdoptWalletsResult::Refused) return refused(*copied);
        if (NextRecoveryStep(*copied) != RecoveryNextStep::Done || !copied->recoveryTarget ||
            copied->wallets.size() != preview->wallets.size()) return {{}, "verify_failed"};
        for (size_t i = 0; i < preview->wallets.size(); ++i) {
            if (preview->wallets[i].id != copied->wallets[i].id ||
                preview->wallets[i].name != copied->wallets[i].name) return {{}, "source_changed"};
        }
        leftBehind |= OldFolderStillHoldsData(*copied);
    } else if (preview->result != AdoptWalletsResult::AlreadyAdopted || !preview->recoveryTarget) {
        return {{}, "verify_failed"};
    }
    if (!CompleteCopy(target, source)) return {{}, "verify_failed"};
    return {target, {}, {}, leftBehind};
}

WalletStartup SelectDesktopWallet(QSettings& settings, const QString& original,
                                  const InspectFolder& inspect, const CopyWallets& copy) {
    using History = WalletFolderStatus::History;
    const auto selected = settings.value(kActiveDirAfterLegacySnapshotKey).toString();
    const auto recovered = settings.value(kRecoveredWalletDirKey).toString();
    const bool useOld = settings.value(kUsePreservedLegacyDirKey, false).toBool();
    if (settings.status() != QSettings::NoError) return {{}, "settings_failed"};
    if (!selected.isEmpty() && !QFileInfo(selected).isDir()) return {{}, "selected_missing", selected};

    // After an upgrade the recovered folder evolves independently. Never
    // refresh it from the preserved original, even if wallets were deleted.
    if (!recovered.isEmpty()) {
        if (selected.isEmpty()) return {{}, "settings_failed"};
        if (!useOld && !SameFolder(selected, recovered)) return {selected};
        if (!CompleteCopy(recovered, original)) return {{}, "recovery_missing", recovered};
        return {recovered};
    }
    // A previous desktop release may already have completed recovery.
    if (!selected.isEmpty()) {
        const auto marker = ReadWalletRecoveryMarker(selected);
        if (marker && marker->state == RecoveryMarkerState::Complete) {
            if (marker->wallets == 0) return {selected}; // SelectNewFullHistoryFolder: nothing was copied
            if (!CompleteCopy(selected, original)) return {{}, "recovery_missing", selected};
            return {selected};
        }
        if (marker || QFileInfo(selected).fileName().startsWith("Dinero-recovered-"))
            return {{}, "recovery_missing", selected};
    }
    if (!selected.isEmpty() && !useOld &&
        (!QFileInfo(selected).fileName().startsWith("Dinero-current-") ||
         !SameFolder(QFileInfo(selected).absolutePath(), QFileInfo(original).absolutePath())))
        return {selected}; // externally selected location
    if (!QFileInfo(original).isDir()) return {{}, "source_missing", original};

    const auto source = inspect(original);
    if (!source) return {{}, "no_status", original};
    if (source->history == History::CurrentOrFull ||
        (source->history == History::Missing && !source->hasWallets))
        return {selected.isEmpty() || useOld ? original : selected};
    if (!source->hasWallets) {
        if (!selected.isEmpty()) return {selected};
        const auto fresh = NewDesktopWalletFolder(QFileInfo(original).absolutePath(), QStringLiteral("Dinero-current-"));
        if (fresh.isEmpty() || !QDir().mkdir(fresh)) return {{}, "target_not_writable"};
        settings.setValue(kActiveDirAfterLegacySnapshotKey, fresh);
        settings.setValue(kUsePreservedLegacyDirKey, false);
        settings.sync();
        if (settings.status() != QSettings::NoError) return {{}, "settings_failed", fresh};
        return {fresh};
    }

    // An earlier "start separate" may already have created new wallets.
    // Keep that set available and never use its directory as a copy target.
    bool twoSets = false;
    if (!selected.isEmpty()) {
        const auto current = inspect(selected);
        if (!current || current->history == History::Legacy || current->history == History::ShieldedRebuild)
            return {{}, "no_status", selected};
        twoSets = current->hasWallets;
    }
    const auto pending = ResumableWalletRecoveryTarget(settings, original);
    const auto target = pending ? *pending : NewDesktopWalletFolder(
        QFileInfo(original).absolutePath(), QStringLiteral("Dinero-recovered-"));
    if (target.isEmpty() || SameFolder(target, selected)) return {{}, "target_not_writable"};
    auto result = copy(original, target);
    if (result.directory.isEmpty()) {
        // An unavailable OLD copy must not also take away a functioning,
        // separately funded wallet the user was already using.
        if (twoSets && !useOld) result.directory = selected;
        return result;
    }
    if (!CompleteCopy(result.directory, original)) return {{}, "verify_failed"};
    settings.setValue(kRecoveredWalletDirKey, result.directory);
    settings.setValue(kActiveDirAfterLegacySnapshotKey, twoSets ? selected : result.directory);
    settings.setValue(kUsePreservedLegacyDirKey, twoSets && useOld);
    settings.sync();
    if (settings.status() != QSettings::NoError) return {{}, "settings_failed", result.directory};
    ForgetPendingWalletRecovery(settings);
    if (twoSets && !useOld) result.directory = selected;
    return result;
}

} // namespace dinero::qt
