#include "daemonlifetime.h"

#include "daemonoutput.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QLocale>
#include <QProcess>

namespace dinero::qt {

QStringList daemonLifetimeArgs() {
    return {QStringLiteral("--embedded-parent-pid=%1").arg(QCoreApplication::applicationPid()),
            QStringLiteral("--stop-when-stdin-closes=1")};
}

void stopDaemonOrKill(QProcess* daemon, int waitMs) {
    if (!daemon || daemon->state() == QProcess::NotRunning) return;
    daemon->closeWriteChannel();
    // The same request for a node of an older version. It has no effect on
    // Windows, where the node has no window that could receive it.
    daemon->terminate();
    if (daemon->waitForFinished(waitMs) || daemon->state() == QProcess::NotRunning) return;
    qWarning() << "The node did not stop; ending it";
    daemon->kill();
    daemon->waitForFinished(3000);
}

std::optional<DaemonStartup> readDaemonStartup(const QString& datadir) {
    // Every start empties this file first, so it only holds the current one.
    QFile log(daemonOutputLogPath(datadir));
    if (!log.open(QIODevice::ReadOnly)) return std::nullopt;
    constexpr qint64 kTailBytes = 64 * 1024;
    if (log.size() > kTailBytes) log.seek(log.size() - kTailBytes);
    const QByteArray text = log.read(kTailBytes);

    // The last line may still be being written.
    const QByteArray mark = QByteArrayLiteral("[Startup] ");
    for (qsizetype end = text.lastIndexOf('\n'); end > 0;) {
        const qsizetype begin = text.lastIndexOf('\n', end - 1) + 1;
        if (const QByteArray line = text.mid(begin, end - begin).trimmed(); line.startsWith(mark)) {
            const QList<QByteArray> words = line.mid(mark.size()).split(' ');
            DaemonStartup startup{QString::fromLatin1(words[0])};
            if (words.size() == 2) {
                const QList<QByteArray> counts = words[1].split('/');
                bool doneOk = false, totalOk = false;
                const qint64 done = counts[0].toLongLong(&doneOk);
                const qint64 total = counts.size() == 2 ? counts[1].toLongLong(&totalOk) : 0;
                if (doneOk && totalOk && done >= 0 && total >= done) {
                    startup.done = done;
                    startup.total = total;
                }
            }
            return startup;
        }
        end = begin - 1;
    }
    return std::nullopt;
}

bool daemonIsLoadingChain(const std::optional<DaemonStartup>& startup) {
    return startup && (startup->step == QLatin1String("snapshot") || startup->step == QLatin1String("state") ||
                       startup->step == QLatin1String("blocks"));
}

QString daemonStartupText(const DaemonStartup& startup) {
    const QString& step = startup.step;
    if (step == QLatin1String("snapshot"))
        return startup.total > 0
            ? QStringLiteral("Reading the starting snapshot: %1%").arg(int(100.0 * startup.done / startup.total))
            : QStringLiteral("Reading the starting snapshot");
    if (step == QLatin1String("state")) return QStringLiteral("Checking the starting snapshot");
    if (step == QLatin1String("blocks"))
        return startup.total > 0
            ? QStringLiteral("Opening the chain: block %1 of %2")
                  .arg(QLocale().toString(startup.done), QLocale().toString(startup.total))
            : QStringLiteral("Opening the chain");
    if (step == QLatin1String("wallets")) return QStringLiteral("Opening your wallets");
    if (step == QLatin1String("network")) return QStringLiteral("Connecting to the network");
    if (step == QLatin1String("ready")) return QStringLiteral("Almost ready");
    return QStringLiteral("Opening your local chain data");
}

}  // namespace dinero::qt
