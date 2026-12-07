#include "walletrecoverypending.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <string_view>

#include "walletrecoverypolicy.h"

namespace dinero::qt {
namespace {

QString Key() { return QString::fromLatin1(kPendingWalletRecoveryKey); }

// One spelling per folder: links resolved when the folder exists.
QString SameFolderSpelling(const QString& path) {
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(info.absoluteFilePath()) : canonical;
}

}  // namespace

void RememberPendingWalletRecovery(QSettings& settings, const QString& target) {
    settings.setValue(Key(), target);
    settings.sync();
}

void ForgetPendingWalletRecovery(QSettings& settings) {
    settings.remove(Key());
    settings.sync();
}

std::optional<QString> ResumableWalletRecoveryTarget(QSettings& settings, const QString& oldFolder) {
    const QString target = settings.value(Key()).toString();
    if (target.isEmpty()) return std::nullopt;
    if (!QFileInfo(target).isDir()) {
        ForgetPendingWalletRecovery(settings);
        return std::nullopt;
    }
    QFile file(QDir(target).filePath(QString::fromLatin1(kWalletRecoveryTargetMarker)));
    // No marker yet: the copy was stopped before dinerod wrote one. Keep the
    // folder remembered; there is nothing to resume from it yet.
    if (!file.open(QIODevice::ReadOnly)) return std::nullopt;
    const QByteArray contents = file.read(64 * 1024);
    const auto marker = ParseRecoveryMarker(
        std::string_view(contents.constData(), static_cast<size_t>(contents.size())));
    if (marker.source.empty() ||
        SameFolderSpelling(QString::fromStdString(marker.source)) != SameFolderSpelling(oldFolder))
        return std::nullopt;
    return target;
}

}  // namespace dinero::qt
